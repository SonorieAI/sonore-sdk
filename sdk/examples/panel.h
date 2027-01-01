// SPDX-License-Identifier: Apache-2.0
// The window most of these examples open: their controls in cards, the output's
// spectrum and level, and a keyboard for an instrument, in the SDK's own look.
//
// Example code, to copy and change, and not part of the SDK. It takes two
// things from a plugin: the example::Feeds its DSP fills (feeds.h), and
// createEditor(), which returns a Panel made from the descriptor.
//
// A plugin with none of this opens the SDK's generic editor, which needs no
// code at all. examples/showcase is a window designed for one plugin.
#pragma once

#include <sonore/gfx/audio_display.h>
#include <sonore/gfx/containers.h>
#include <sonore/gfx/level_meter.h>
#include <sonore/gfx/midi_keyboard.h>
#include <sonore/gfx/plugin_editor.h>
#include <sonore/gfx/preset_bar.h>
#include <sonore/gfx/viewport.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "feeds.h"

namespace example {

namespace gfx = sonore::gfx;

/** One parameter: its name, the control its kind asks for, and its value. */
class Cell : public gfx::Widget {
public:
  static constexpr float kWidth = 80.0f, kHeight = 98.0f;

  Cell(const sonore::ParamInfo& info, int index, const gfx::EditorHost& host,
       std::function<void(gfx::ComboBox&)> openMenu) {
    setAccessibilityIgnored(true); // the control inside says it all
    name_.setText(info.label);
    name_.setJustify(gfx::Justify::Centred);
    value_.setJustify(gfx::Justify::Centred);
    addChild(&name_);

    const bool named = info.valueNames != nullptr && info.stepCount > 1;
    if (named) {
      combo_.reset(new gfx::ComboBox());
      combo_->onOpenMenu = std::move(openMenu);
      comboBinding_.reset(new gfx::ComboAttachment(*combo_, info, index, host));
      addChild(combo_.get());
      return;
    }
    if (info.stepCount == 2) {
      button_.reset(new gfx::Button(info.label));
      buttonBinding_.reset(new gfx::ButtonAttachment(*button_, info, index, host));
      name_.setText("");
      addChild(button_.get());
      return;
    }
    slider_.reset(new gfx::Slider(gfx::Slider::Style::Rotary));
    sliderBinding_.reset(new gfx::SliderAttachment(*slider_, info, index, host));
    sliderBinding_->onDisplayChanged = [this](const std::string& text) { value_.setText(text); };
    addChild(&value_);
    if (info.readOnly) { // what the plugin says, rather than what it is told
      shown_ = 0.0;
      bar_.reset(new gfx::ProgressBar());
      bar_->setSource(&shown_);
      addChild(bar_.get());
    } else {
      addChild(slider_.get());
    }
  }

  /** The host's value, which automation and a preset move as well. */
  void sync() {
    if (comboBinding_) comboBinding_->sync();
    if (buttonBinding_) buttonBinding_->sync();
    if (sliderBinding_) sliderBinding_->sync();
    if (bar_) {
      shown_ = (double) slider_->value();
      bar_->tick();
    }
  }

  void resized() override {
    const float w = localBounds().w, middle = w * 0.5f;
    name_.setFont(font().withHeight(12.5f));
    name_.setBounds({0.0f, 2.0f, w, 18.0f});
    value_.setBounds({0.0f, 78.0f, w, 18.0f});
    if (slider_) slider_->setBounds({middle - 27.0f, 22.0f, 54.0f, 54.0f});
    const float wide = (std::min)(w - 4.0f, 120.0f);
    if (bar_) bar_->setBounds({middle - wide * 0.5f, 42.0f, wide, 14.0f});
    if (combo_) combo_->setBounds({middle - wide * 0.5f, 35.0f, wide, 28.0f});
    if (button_) button_->setBounds({middle - wide * 0.5f, 35.0f, wide, 28.0f});
  }

private:
  gfx::Label name_, value_;
  std::unique_ptr<gfx::ComboBox> combo_;
  std::unique_ptr<gfx::Button> button_;
  std::unique_ptr<gfx::Slider> slider_;
  std::unique_ptr<gfx::ProgressBar> bar_;
  double shown_ = 0.0;
  // Destroyed first: each lets go of the control above it.
  std::unique_ptr<gfx::ComboAttachment> comboBinding_;
  std::unique_ptr<gfx::ButtonAttachment> buttonBinding_;
  std::unique_ptr<gfx::SliderAttachment> sliderBinding_;
};

/** The parameters of one group, side by side, under its name. */
class Card : public gfx::Widget {
public:
  static constexpr float kPadding = 10.0f;

  explicit Card(std::string title) : title_(std::move(title)) { setAccessibleName(title_); }

  void add(std::unique_ptr<Cell> cell) {
    addChild(cell.get());
    cells_.push_back(std::move(cell));
  }
  int numCells() const { return (int) cells_.size(); }
  void sync() {
    for (auto& cell : cells_) cell->sync();
  }

  float header() const { return title_.empty() ? 8.0f : 28.0f; }
  int rowsFor(int columns) const { return (numCells() + columns - 1) / columns; }
  float widthFor(int columns) const { return kPadding * 2.0f + Cell::kWidth * (float) columns; }
  /** As many as fit, in rows of the same length where there is more than one. */
  int columnsIn(float width) const {
    const int fit = (std::max)(1, (int) ((width - kPadding * 2.0f) / Cell::kWidth));
    const int rows = rowsFor(fit);
    return rows <= 1 ? numCells() : (numCells() + rows - 1) / rows;
  }
  float heightFor(int columns) const {
    return header() + Cell::kHeight * (float) rowsFor(columns) + 8.0f;
  }

  void setColumns(int columns) { columns_ = (std::max)(1, columns); }
  int columns() const { return columns_; }

  void resized() override {
    const float each = (localBounds().w - kPadding * 2.0f) / (float) columns_;
    for (int i = 0; i < numCells(); ++i)
      cells_[(size_t) i]->setBounds({kPadding + each * (float) (i % columns_),
                                     header() + Cell::kHeight * (float) (i / columns_), each, Cell::kHeight});
  }

  void paint(gfx::Graphics& g) override {
    gfx::LookAndFeel& lf = lookAndFeel();
    const gfx::Rect r = localBounds();
    g.setColour(lf.panel().withMultipliedAlpha(0.45f));
    g.fillRoundedRect(r, 12.0f);
    g.setColour(lf.outline().withMultipliedAlpha(0.6f));
    g.drawRoundedRect(r.reduced(0.5f), 11.5f, 1.0f);
    if (title_.empty()) return;
    g.setColour(lf.dimText());
    font().drawIn(g, title_, {14.0f, 7.0f, r.w - 28.0f, 18.0f}, gfx::Justify::Left);
  }

private:
  std::string title_;
  std::vector<std::unique_ptr<Cell>> cells_;
  int columns_ = 1;
};

class Panel : public gfx::AudioProcessorEditor {
public:
  /** `feeds` is the DSP's, or null for a plugin with no sound of its own. */
  Panel(const sonore::PluginDescriptor& desc, const gfx::EditorHost& host, Feeds* feeds, bool showsSound = true)
      : title_(desc.name), feeds_(feeds), presets_(host.presets) {
    setLookAndFeel(&look_); // every control inside inherits it
    setAccessibilityIgnored(true);

    light_.setToggleable(true);
    light_.onToggle = [this](bool on) {
      look_.setScheme(on ? gfx::LookAndFeel_Sonore::Light : gfx::LookAndFeel_Sonore::Dark);
      if (feeds_) feeds_->light = on;
      repaint();
    };
    if (feeds_ && feeds_->light) light_.setToggled(true);
    addChild(&light_);
    if (presets_.manager()) addChild(&presets_);

    if (feeds_ && showsSound) {
      spectrum_.reset(new gfx::SpectrumView());
      spectrum_->setFeeds(&feeds_->spectrum);
      meter_.reset(new gfx::LevelMeter());
      meter_->setFeed(&feeds_->level);
      addChild(spectrum_.get());
      addChild(meter_.get());
    }

    // A card for each group, in the order the table first names it.
    std::vector<std::string> names;
    for (int i = 0; i < desc.numParams; ++i) {
      const sonore::ParamInfo& info = desc.params[i];
      if (info.hidden) continue;
      const std::string group = info.group ? info.group : "";
      size_t at = 0;
      while (at < names.size() && names[at] != group) ++at;
      if (at == names.size()) {
        names.push_back(group);
        cards_.push_back(std::unique_ptr<Card>(new Card(group)));
        controls_.addChild(cards_.back().get());
      }
      cards_[at]->add(std::unique_ptr<Cell>(
          new Cell(info, i, host, [this](gfx::ComboBox& box) { openComboMenu(box); })));
    }
    controls_.setAccessibilityIgnored(true);
    view_.setViewedComponent(&controls_); // a host may make the window too short for them
    addChild(&view_);

    if (host.noteOn) { // which only an instrument is given
      keyboard_.reset(new gfx::MidiKeyboard());
      keyboard_->setRange(36, 84);
      keyboard_->onNoteOn = host.noteOn;
      keyboard_->onNoteOff = host.noteOff;
      addChild(keyboard_.get());
    }
    setSize(SONORE_UI_WIDTH, SONORE_UI_HEIGHT);
  }

  ~Panel() override {
    if (keyboard_) keyboard_->allNotesOff(); // closed with a key down: nobody else can let it go
  }

  void editorTick(double now) override {
    const double dt = last_ > 0.0 ? now - last_ : 0.0;
    last_ = now;
    for (auto& card : cards_) card->sync();
    if (presets_.manager()) presets_.tick();
    if (spectrum_) {
      spectrum_->setSampleRate(feeds_->sampleRate.load(std::memory_order_relaxed));
      spectrum_->update(dt);
      meter_->update(dt);
    }
    if (keyboard_ && feeds_)
      for (int note = 0; note < 128; ++note) {
        const bool down = feeds_->keys[note].load(std::memory_order_relaxed);
        if (down == shownKeys_[note]) continue; // only what changed: the mouse holds keys as well
        shownKeys_[note] = down;
        keyboard_->setNoteHeld(note, down);
      }
  }

  void paint(gfx::Graphics& g) override {
    gfx::LookAndFeel& lf = lookAndFeel();
    g.fillAll(lf.background());
    g.setColour(lf.text());
    if (titleFont_.typeface() != font().typeface()) titleFont_ = font().withHeight(18.0f);
    titleFont_.drawIn(g, title_, titleArea_, gfx::Justify::Left);
  }

  void resized() override {
    const float w = localBounds().w, h = localBounds().h, inner = w - kMargin * 2.0f;
    float top = 0.0f;
    if (presets_.manager()) {
      presets_.setBounds({0.0f, 0.0f, w, gfx::PresetBar::kHeight});
      top = gfx::PresetBar::kHeight;
    }
    titleArea_ = {kMargin, top + 11.0f, inner - 90.0f, 26.0f};
    light_.setBounds({w - kMargin - 72.0f, top + 11.0f, 72.0f, 26.0f});
    top += 48.0f;

    float bottom = h - kMargin;
    if (keyboard_) {
      const float keys = (std::min)(84.0f, h * 0.2f);
      keyboard_->setBounds({kMargin, bottom - keys, inner, keys});
      bottom -= keys + kGap;
    }

    // The controls take what they need, and the picture of the sound the rest:
    // where there is none left, the sound is what goes.
    const float needed = layOut(inner);
    const float left = bottom - top - needed - kGap;
    const bool room = left >= 60.0f;
    if (spectrum_) {
      spectrum_->setVisible(room);
      meter_->setVisible(room);
      if (room) {
        spectrum_->setBounds({kMargin, top, inner - 44.0f, left});
        meter_->setBounds({w - kMargin - 32.0f, top, 32.0f, left});
        top += left + kGap;
      }
    }
    const float viewed = (std::max)(0.0f, bottom - top);
    view_.setBounds({kMargin, top, inner, viewed});
    controls_.setBounds({0.0f, 0.0f, inner, needed});
    if (needed > viewed) { // a bar down the side, and the cards clear of it
      const float narrow = inner - gfx::ScrollBar::kThickness - 4.0f;
      controls_.setBounds({0.0f, 0.0f, narrow, layOut(narrow)});
    }
    view_.contentResized();
  }

private:
  static constexpr float kMargin = 18.0f, kGap = 12.0f;

  /** The cards in rows `width` wide, each row filled. Returns their height. */
  float layOut(float width) {
    float y = 0.0f;
    for (size_t first = 0; first < cards_.size();) {
      // As many cards as fit beside each other, and the rows of the tallest.
      size_t end = first;
      int rows = 1;
      for (float used = 0.0f; end < cards_.size(); ++end) {
        const int columns = cards_[end]->columnsIn(width);
        used += cards_[end]->widthFor(columns) + (end > first ? kGap : 0.0f);
        if (end > first && used > width) break;
        rows = (std::max)(rows, cards_[end]->rowsFor(columns));
      }
      // A card beside a taller one uses the same rows, and is narrower for it.
      float spare = width - kGap * (float) (end - first - 1), height = 0.0f;
      int columns = 0;
      for (size_t i = first; i < end; ++i) {
        Card& card = *cards_[i];
        card.setColumns((card.numCells() + rows - 1) / rows);
        columns += card.columns();
        spare -= card.widthFor(card.columns());
        height = (std::max)(height, card.heightFor(card.columns()));
      }
      float x = 0.0f;
      for (size_t i = first; i < end; ++i) {
        const int mine = cards_[i]->columns();
        const float w = cards_[i]->widthFor(mine) + spare * (float) mine / (float) columns;
        cards_[i]->setBounds({x, y, w, height});
        x += w + kGap;
      }
      y += height + (end < cards_.size() ? kGap : 0.0f);
      first = end;
    }
    return y;
  }

  gfx::LookAndFeel_Sonore look_; // declared first: everything below draws with it
  std::string title_;
  Feeds* feeds_;
  gfx::PresetBar presets_;
  gfx::Button light_{"Light"};
  std::unique_ptr<gfx::SpectrumView> spectrum_;
  std::unique_ptr<gfx::LevelMeter> meter_;
  std::unique_ptr<gfx::MidiKeyboard> keyboard_;
  std::vector<std::unique_ptr<Card>> cards_;
  gfx::Widget controls_;
  gfx::Viewport view_;
  gfx::Font titleFont_;
  gfx::Rect titleArea_;
  bool shownKeys_[128] = {};
  double last_ = 0.0;
};

} // namespace example
