// SPDX-License-Identifier: Apache-2.0
//
// Binding the native UI to plugin parameters, and the editor a plugin gets
// when it says nothing about its own.
//
// ── Why the widgets did not do this themselves ──────────────────────────────
//
// A Slider knows what a drag means and nothing about audio. This file is
// where the two meet: the same reason a parameter attachment is kept separate
// from the slider it drives.
//
// The split is what makes both testable: the widget's rules can be checked
// with no plugin, and the binding's rules -- which curve, which gesture, which
// direction the value flows -- can be checked with no window.
//
// ── The loop this has to avoid ──────────────────────────────────────────────
//
// A host changes a parameter, the editor updates its knob, the knob reports a
// change, the plugin sets the parameter, the host notices... In a DAW with
// automation running that loop closes thirty times a second and the parameter
// never settles. Everything arriving FROM the host uses setValue(notify=false),
// and that is not an optimisation.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../param_indication.h"
#include "../plugin.h"
#include "concertina.h"
#include "layout.h"
#include "midi_keyboard.h"
#include "value_box.h"
#include "widgets.h"

namespace sonore {

class PresetManager; // user_presets.h

namespace gfx {

/**
 * What an editor needs from whatever is hosting it.
 *
 * Function objects rather than an interface to implement, so the CLAP, VST3,
 * AU and standalone paths each supply four lambdas rather than each growing a
 * subclass -- and so a test can supply four lambdas of its own.
 */
struct EditorHost {
  /** The parameter's PLAIN value, in its own units. */
  std::function<float(int index)> getParameter;
  /** [main-thread] Set parameter `index` to `plain`, in its own units: an edit.
   *  The attachments bracket every call with beginGesture and endGesture. */
  std::function<void(int index, float plain)> setParameter;
  /** A drag is one automation edit and one undo step. */
  std::function<void(int index)> beginGesture;
  /** Closes the gesture beginGesture opened on `index`. */
  std::function<void(int index)> endGesture;

  /**
   * Notes from an on-screen keyboard. Velocity is 0..1.
   *
   * Left EMPTY by an effect, and that is how the editor decides whether to show
   * a keyboard at all: a wrapper sets these only for an instrument, so nothing
   * has to pass an "is this a synth" flag down three layers to arrive at the
   * same answer the descriptor already had.
   */
  std::function<void(int note, float velocity)> noteOn;
  /** The on-screen key for `note`, a MIDI note number, was let go. */
  std::function<void(int note)> noteOff;
  /**
   * [main-thread] Any channel message to the DSP, for what noteOn and noteOff
   * cannot say: a pitch or modulation wheel, a pedal, or an MPE keyboard's --
   *
   *     mpeKeyboard.onMpeMessage = host.sendMidi;
   *
   * It arrives with the block's MIDI, in the order sent, and is not reported
   * to the host. System messages are ignored. Empty when the plugin takes no
   * MIDI, and in an LV2 host that cannot carry it.
   */
  std::function<void(const MidiMessage&)> sendMidi;

  /**
   * The user right-clicked parameter `index`. Ask the HOST for its menu.
   *
   * Not our menu. Right-clicking a knob in any DAW opens the host's own list --
   * MIDI learn, assign automation, remove automation, reset to default -- and
   * every format has a call for it: clap_host_context_menu, VST3's
   * IComponentHandler3. Only the wrapper can reach those, so the editor asks
   * and the wrapper answers.
   *
   * Left empty by a host that offers nothing, and then a right-click does
   * nothing -- which is the honest outcome. Drawing our own menu of things the
   * host would have offered would be inventing a list we cannot fulfil.
   *
   * Coordinates are relative to the plugin's own window, which is what the
   * extensions ask for.
   */
  std::function<void(int index, int x, int y)> showContextMenu;

  /** [main-thread] What the host says of parameter `index`, for its control to
   *  show: mapped to a hardware knob, automated. Null for an index that is no
   *  parameter; the function itself may be empty. The attachments put its
   *  colour on their control (Widget::setMark). */
  std::function<const ParamIndication*(int index)> indication;

  /**
   * The plugin instance's presets -- factory and the user's own -- or null.
   *
   * A pointer to what the wrapper's instance owns, not a copy: the selection
   * and the "modified" marker belong to the instance and outlive every
   * editor, so closing the window and opening it again shows the same preset.
   * Null where a format offers no preset bar (a test's four lambdas, a host
   * that drives an editor itself), and then the bar is simply not there.
   * See gfx/preset_bar.h.
   */
  PresetManager* presets = nullptr;

  /**
   * Whether getParameter, called right after setParameter, gives the value the
   * parameter took -- which need not be the one it was given: put on an
   * interval, changed again by whoever heard of it, or refused. The control then
   * shows that value. False where the host may answer a moment later, and the
   * control shows what it set until the next sync. editorHostFor() sets it.
   */
  bool readsBack = false;

  /**
   * The next value above or below `plain` that a parameter with an interval can
   * have, in its own units: what an arrow key or a notch of the wheel has to
   * reach. `plain` itself where there is none: past the last one, and for a
   * parameter that takes every value. Not asked about a parameter with a
   * stepCount, whose ParamInfo says where its steps are. May be empty.
   */
  std::function<float(int index, float plain, bool up)> nextValue;
};

namespace detail {
/** The host's mark for a parameter, put on its control. */
inline void showIndication(Widget& control, const EditorHost& host, int index) {
  if (!host.indication) return;
  const ParamIndication* said = host.indication(index);
  control.setMark(Colour::fromARGB(said ? said->colour() : 0));
}

/** What a control bound to parameter `index` tells of it: which one it is, to
 *  a host that asks, and the host's own menu on a right click. */
inline void bindToParameter(Widget& control, const EditorHost& host, int index) {
  control.setParameterIndex(index);
  if (!host.showContextMenu) return;
  const std::function<void(int, int, int)> show = host.showContextMenu;
  control.setHostMenu([show, index](const MouseEvent& e) {
    show(index, (int) e.rootPosition.x, (int) e.rootPosition.y);
  });
}
/** The undoing of it, for a control that outlives its attachment. */
inline void unbindFromParameter(Widget& control) {
  control.setParameterIndex(-1);
  control.setHostMenu(nullptr);
  control.setMark(Colour::fromARGB(0));
}

/** Whether a slider on parameter `index` moves from value to value: one with
 *  steps, or with an interval, which the host is asked about. */
inline bool hasSteps(const ParamInfo& info, const EditorHost& host, int index) {
  return info.stepCount > 1 || (host.nextValue && host.nextValue(index, info.minValue, true) > info.minValue);
}

/**
 * An attachment's hold on its control.
 *
 * A control may be given its next attachment while the last one still exists:
 * attachment.reset(new SliderAttachment(...)) constructs before it destroys.
 * So an attachment that goes takes its callbacks out of the control only while
 * they are its own, and the control says whose they are. A control that has
 * gone first is nobody's, and is not touched.
 */
class ControlBinding {
public:
  /** `steps`: the attachment gives a slider its nextStep. */
  ControlBinding(Widget& control, const EditorHost& host, int index, bool steps = false)
      : steps_(steps), tookSteps_(control.binding_ && *control.binding_) {
    // The last attachment's menu and mark, which this host may not replace.
    if (control.binding_) unbindFromParameter(control);
    control.binding_ = std::make_shared<const bool>(steps);
    mine_ = control.binding_;
    bindToParameter(control, host, index);
  }
  /** A copied attachment is not the one the control calls. */
  ControlBinding(const ControlBinding&) {}
  ControlBinding& operator=(const ControlBinding&) = delete;

  /** Whether this attachment gives the slider its nextStep. One that does not
   *  leaves it alone: it is the plugin's own. */
  bool givesSteps() const { return steps_; }
  /** Whether it took the slider over from an attachment that gave it one. */
  bool tookSteps() const { return tookSteps_; }

  /** Name the control for a reader, unless the plugin did. */
  void giveName(Widget& control, const char* label) const {
    const std::string& name = control.accessibleName();
    if (!name.empty() && name != control.nameFromBinding_) return;
    control.nameFromBinding_ = label ? label : "";
    control.setAccessibleName(control.nameFromBinding_);
  }

  /** Expired once this attachment has gone, or its control has: what a handler
   *  holds over a call to the host, which may answer with either. */
  std::weak_ptr<const bool> hold() const { return mine_; }

  /** True once, and only while the control is still wired to this attachment,
   *  which then takes its callbacks out. */
  bool release(Widget& control) {
    if (mine_.expired()) return false;
    control.binding_.reset();
    unbindFromParameter(control);
    return true;
  }

private:
  std::weak_ptr<const bool> mine_;
  bool steps_ = false, tookSteps_ = false;
};
} // namespace detail

/**
 * Binds one Slider to one parameter.
 *
 * Conversion goes through toNormalisedValue/toPlainValue -- the SAME curve the
 * host's automation lane uses. A knob with its own curve would sit at a
 * different place from the lane drawing the same value, and a user would be
 * right to call that a bug.
 */
class SliderAttachment {
public:
  /**
   * [main-thread] Bind `slider` to parameter `index`, described by `info`.
   *
   * Gives the slider the parameter's default, and its label for a screen
   * reader unless the plugin gave it a name; disables it for a read-only
   * parameter, takes over its onDragStart, onDragEnd and onValueChange, and
   * syncs it to the host's value. `slider` and `info` are kept by reference and
   * must outlive this; `host` is copied. A slider that already has an attachment
   * is this one's from here on.
   */
  SliderAttachment(Slider& slider, const ParamInfo& info, int index, EditorHost host)
      : slider_(slider), info_(info), index_(index), host_(std::move(host)),
        binding_(slider_, host_, index_, detail::hasSteps(info, host_, index)) {
    slider_.setDefaultValue((float) toNormalisedValue(info_, info_.defaultValue));
    binding_.giveName(slider_, info_.label);

    // A read-only parameter is SHOWN here and never set: the slider is
    // disabled, and nothing below reaches the host for it (see uiMayWrite).
    slider_.setEnabled(!info_.readOnly);
    // A drag that began on the last parameter is not one of this one: the next
    // move would put it where the hand had taken the other.
    slider_.abandonDrag();
    if (binding_.tookSteps()) slider_.nextStep = nullptr; // the last parameter's
    if (binding_.givesSteps())
      slider_.nextStep = [this](float value, bool up) {
        const float plain = (float) toPlainValue(info_, value);
        if (info_.stepCount <= 1) return (float) toNormalisedValue(info_, host_.nextValue(index_, plain, up));
        const int at = stepIndexOf(info_, plain);
        return (float) toNormalisedValue(info_, stepValueOf(info_, up ? at + 1 : at - 1));
      };
    slider_.onDragStart = [this]() {
      open_ = true;
      if (!info_.readOnly && host_.beginGesture) host_.beginGesture(index_);
    };
    slider_.onDragEnd = [this]() {
      // Not of a drag that began on the last parameter: that one ended with
      // its attachment, and the host was told of no beginning for this one.
      if (!open_) return;
      open_ = false;
      if (!info_.readOnly && host_.endGesture) host_.endGesture(index_);
    };
    slider_.onValueChange = [this](float normalised) {
      if (!info_.readOnly && host_.setParameter) {
        // Whoever hears of the change may take the panel away, and this with
        // it: the call is made on a copy, and this is read only if still here.
        const std::weak_ptr<const bool> held = binding_.hold();
        const std::function<void(int, float)> set = host_.setParameter;
        set(index_, (float) toPlainValue(info_, normalised));
        if (held.expired()) return;
        readBack();
      }
      showValue();
    };
    slider_.setAccessibleValueText(displayText());
    sync();
  }

  /** Unhooks the slider, unless another attachment has taken it over, and ends
   *  a drag still in progress: an editor closed in the middle of one. A host
   *  that is never told the drag is over keeps the parameter latched and plays
   *  none of its automation. */
  ~SliderAttachment() {
    if (binding_.release(slider_)) {
      if (binding_.givesSteps()) slider_.nextStep = nullptr;
      slider_.onValueChange = nullptr;
      slider_.onDragStart = nullptr;
      slider_.onDragEnd = nullptr;
      slider_.setAccessibleValueText(std::string()); // which nobody keeps true now
      slider_.abandonDrag(); // ended below, for the host
    }
    if (open_ && host_.endGesture) host_.endGesture(index_);
  }
  SliderAttachment(const SliderAttachment&) = delete; // the slider calls this one
  SliderAttachment& operator=(const SliderAttachment&) = delete;

  /** Pull the current value from the host. Called on the UI tick, so a knob
   *  follows automation and a preset load. */
  void sync() {
    detail::showIndication(slider_, host_, index_);
    if (!host_.getParameter) return;
    const float before = slider_.value();
    slider_.setValue((float) toNormalisedValue(info_, host_.getParameter(index_)), /*notify=*/false);
    if (onDisplayChanged || slider_.value() != before) showValue();
  }

  /** The same text the host's generic panel shows, from the same function.
   *  Two readouts disagreeing about one parameter is the kind of thing a user
   *  reports as "the plugin is wrong". */
  std::string displayText() const {
    char text[64];
    formatParamValue(info_, (float) toPlainValue(info_, slider_.value()), text, sizeof(text));
    return text;
  }

  /**
   * A value somebody TYPED. False when it is not a number this parameter can
   * use, so the box can keep the field open rather than reverting.
   *
   * Through parseParamValue, which is the same function the host's own "enter
   * a value" box goes through. Two parsers for one parameter is two places for
   * "2.3 kHz" to mean different things.
   *
   * Wrapped in a gesture, because that is what makes it ONE automation edit and
   * ONE undo step. A bare setParameter with no begin/end around it is a write
   * the host cannot group: the DAW records a point rather than an edit, and
   * undo does not take it back.
   */
  bool setFromText(const std::string& typed) {
    float plain = 0.0f;
    if (info_.readOnly) return false; // a reading, not a setting
    if (!parseParamValue(info_, typed.c_str(), &plain)) return false;
    // Any of the three may be the end of this, as in onValueChange. It is open
    // meanwhile, so the destructor ends it for the host; in the middle of a
    // drag it is part of that.
    const std::weak_ptr<const bool> here = alive_;
    const bool own = !open_;
    open_ = true;
    if (own && host_.beginGesture) host_.beginGesture(index_);
    if (here.expired()) return true;
    const std::function<void(int, float)> set = host_.setParameter;
    if (set) set(index_, plain);
    if (here.expired()) return true;
    if (own) {
      open_ = false;
      if (host_.endGesture) host_.endGesture(index_);
      if (here.expired()) return true;
    }
    if (binding_.hold().expired()) return true; // the slider has gone, or is another's now
    // The knob follows the number, not the other way round -- and without
    // notifying, or it would set the parameter a second time from the value it
    // was just given.
    slider_.setValue((float) toNormalisedValue(info_, plain), /*notify=*/false);
    readBack();
    showValue();
    return true;
  }

  /** displayText(), each time what the slider shows changes -- an edit, a
   *  sync, a typed value -- so a readout beside it can follow. */
  std::function<void(const std::string&)> onDisplayChanged;

private:
  /** After an edit, the slider where the parameter went: with an interval, 5.3
   *  sets 5, and a slider left at 5.3 showed a value nobody hears. */
  void readBack() {
    if (host_.readsBack && host_.getParameter)
      slider_.setValue((float) toNormalisedValue(info_, host_.getParameter(index_)), /*notify=*/false);
  }

  /** The value as text, to a screen reader and to whoever listens. A reader
   *  was told the knob's own 0..1: 1 kHz was "5%". */
  void showValue() {
    const std::string text = displayText();
    slider_.setAccessibleValueText(text);
    if (onDisplayChanged) onDisplayChanged(text);
  }

  Slider& slider_;
  const ParamInfo& info_;
  bool open_ = false;
  int index_;
  EditorHost host_;
  detail::ControlBinding binding_;
  std::shared_ptr<const bool> alive_ = std::make_shared<const bool>(true);
};

/**
 * The same, for a two-state parameter drawn as a toggle.
 *
 * A parameter with exactly two positions is on or off, and a drop-down with two
 * entries is the wrong control for it: two clicks and a moment's reading to do
 * what one click should, and nothing legible at a glance across a row of them.
 * Bypass, invert, sync, mute -- these are switches.
 *
 * The button carries the value NAME rather than a fixed label where the table
 * gives one, so a parameter whose states are "Pre" and "Post" says which it is
 * rather than glowing or not glowing and leaving the user to guess which way
 * round it goes.
 */
class ButtonAttachment {
public:
  /** [main-thread] Bind `button` to the two-position parameter `index`: it
   *  becomes a toggle named for a reader by the parameter's label, disabled for
   *  a read-only parameter, synced now. Each press is one complete edit to the
   *  minimum or the maximum. `button` and `info` must outlive this. */
  ButtonAttachment(Button& button, const ParamInfo& info, int index, EditorHost host)
      : button_(button), info_(info), index_(index), host_(std::move(host)),
        binding_(button_, host_, index_) {
    button_.setToggleable(true);
    button_.setAccessibleName(info_.label);
    button_.setEnabled(!info_.readOnly); // shown, never set: see SliderAttachment
    button_.forgetValueName(); // the last parameter's
    button_.onToggle = [this](bool on) {
      if (info_.readOnly) {
        sync(); // back to what the plugin says
        return;
      }
      // One complete edit, opened and closed around the change -- the same
      // rule a choice follows, and for the same reason: a switch is not a drag
      // and must not leave a gesture open behind it.
      //
      // On copies: a switch may swap the panel it is in, and this goes with it
      // before the edit is over.
      const std::weak_ptr<const bool> held = binding_.hold();
      const EditorHost host = host_;
      const int index = index_;
      const float plain = on ? info_.maxValue : info_.minValue;
      if (host.beginGesture) host.beginGesture(index);
      if (host.setParameter) host.setParameter(index, plain);
      if (host.endGesture) host.endGesture(index);
      if (held.expired()) return;
      if (host_.readsBack) sync(); // where the parameter went, which may be nowhere
      else updateLabel();
    };
    sync();
  }

  /** Unhooks the button, unless another attachment has taken it over, and
   *  gives it back the label it had before this wrote a value's name on it. */
  ~ButtonAttachment() {
    if (!binding_.release(button_)) return;
    button_.onToggle = nullptr;
    button_.forgetValueName();
  }

  /** Pull the host's value -- on at or above the middle of the range -- without
   *  calling onToggle. Called on the UI tick. */
  void sync() {
    detail::showIndication(button_, host_, index_);
    if (!host_.getParameter) return;
    const float plain = host_.getParameter(index_);
    // The MIDPOINT, not equality with maxValue. A host that automates this
    // parameter sends a continuous ramp through it, and a switch that only
    // turned on at exactly 1.0 would flicker off for every frame of the ramp.
    const float middle = (info_.minValue + info_.maxValue) * 0.5f;
    button_.setToggled(plain >= middle, /*notify=*/false);
    updateLabel();
  }

private:
  void updateLabel() {
    const char* name = paramValueName(info_, button_.isToggled() ? 1 : 0);
    if (name && name[0]) {
      // The reader hears the STATE, from the same string that is drawn. A
      // toggle announced only as pressed or not makes the user work out which
      // of two named states that means.
      button_.showValueName(name);
    }
  }

  Button& button_;
  const ParamInfo& info_;
  int index_;
  EditorHost host_;
  detail::ControlBinding binding_;
};

/** The same, for a stepped parameter drawn as a list of named choices. */
class ComboAttachment {
public:
  /** [main-thread] Bind `box` to the stepped parameter `index`: its items become
   *  the value names (the step's value, as the host shows it, where there is no
   *  name), a screen reader is given the parameter's label unless the plugin
   *  gave the box a name, it is disabled for a read-only parameter and synced now. Each choice is one complete
   *  edit. `box` and `info` must outlive this. */
  ComboAttachment(ComboBox& box, const ParamInfo& info, int index, EditorHost host)
      : box_(box), info_(info), index_(index), host_(std::move(host)),
        binding_(box_, host_, index_) {
    std::vector<std::string> items;
    for (int i = 0; i < info_.stepCount; ++i) {
      // valueNames is a BARE POINTER with its own count, and bounds-checking
      // against stepCount instead reads past the end of any table with fewer
      // entries than the control has steps.
      if (info_.valueNames && i < info_.numValueNames) items.push_back(info_.valueNames[i]);
      else {
        // The value and not its place in the list: a control from 2 to 8 in
        // four steps read 0, 1, 2, 3 beside a host that said 2, 4, 6, 8.
        char text[64];
        formatParamValue(info_, stepValueOf(info_, i), text, sizeof(text));
        items.push_back(text);
      }
    }
    binding_.giveName(box_, info_.label);
    box_.setItems(std::move(items));
    box_.setEnabled(!info_.readOnly); // shown, never set: see SliderAttachment
    box_.onChange = [this](int selected) {
      if (info_.readOnly) {
        sync(); // back to what the plugin says
        return;
      }
      // A choice is a complete edit: opened and closed around one change,
      // never left open the way a drag is. On copies, as a button's: given
      // another parameter by the change, this ended the gesture of that one.
      const std::weak_ptr<const bool> held = binding_.hold();
      const EditorHost host = host_;
      const int index = index_;
      // Where step N sits is plugin.h's rule (stepValueOf), the same one the
      // formatter, the LV2 scale points and the VST3 snap read. This list
      // used to spell it for itself.
      const float plain = stepValueOf(info_, selected);
      if (host.beginGesture) host.beginGesture(index);
      if (host.setParameter) host.setParameter(index, plain);
      if (host.endGesture) host.endGesture(index);
      if (!held.expired() && host_.readsBack) sync(); // as a button's
    };
    sync();
  }

  /** Unhooks the box, unless another attachment has taken it over. */
  ~ComboAttachment() {
    if (binding_.release(box_)) box_.onChange = nullptr;
  }

  /** Select the step the host's value is on, without calling onChange. Does
   *  nothing for a parameter with no steps. Called on the UI tick. */
  void sync() {
    detail::showIndication(box_, host_, index_);
    if (!host_.getParameter || info_.stepCount <= 0) return;
    box_.setSelectedIndex(stepIndexOf(info_, host_.getParameter(index_)), /*notify=*/false);
  }

private:
  ComboBox& box_;
  const ParamInfo& info_;
  int index_;
  EditorHost host_;
  detail::ControlBinding binding_;
};

/**
 * The editor a plugin gets when it supplies none of its own.
 *
 * A generic processor editor, and it exists for the usual reason: a plugin must never be faceless. Until now a webview that could not
 * start left the user one line of text and no controls at all -- the plugin
 * played, automated and saved, and nothing in its own window could be touched.
 *
 * It is deliberately a plain list. A generated plugin that wants a face builds
 * one; this is the floor, and a floor that tried to look designed would be a
 * second design to keep in step with the first.
 *
 * -- Groups -----------------------------------------------------------------
 *
 * A plain list stops being a floor somewhere around thirty parameters, where
 * it becomes a wall the user has to read all of to find one control. Every
 * wrapper already reports ParamInfo::group -- CLAP module path, VST3 unit, AU
 * clump, LV2 port group -- so a HOST's own generic panel has been showing
 * these parameters grouped while ours showed them flat. The data was there;
 * only this used none of it.
 *
 * The layout follows what the hosts do with a mixed table: parameters with no
 * group stay at the top as ordinary rows, and each declared group becomes a
 * section under them. A table with no groups at all therefore lays out exactly
 * as it did before -- no panel is built, and the flat list is not a special
 * case of anything.
 *
 * Sections start OPEN, all of them. A closed section is invisible to a screen
 * reader as well as to the eye, so opening collapsed would have taken
 * parameters that used to be reachable and hidden them behind a control the
 * reader cannot see -- the panel paints its headers rather than making them
 * components. Open-by-default keeps every parameter reachable on the first
 * frame and leaves collapsing to the user, which is the direction that cannot
 * lose anything.
 */
class GenericEditor : public Widget {
public:
  /** One parameter row's pitch in logical pixels; its controls are 6 shorter. */
  static constexpr float kRowHeight = 34.0f;
  /** The margin round the rows, and the gap before a slider's readout. */
  static constexpr float kPadding = 12.0f;
  /** The width of the parameter-name column. */
  static constexpr float kLabelWidth = 108.0f;
  /** The width of the value box beside a slider. */
  static constexpr float kValueWidth = 84.0f;
  /** A toggle is a control to press, not a bar to fill the row with. */
  static constexpr float kSwitchWidth = 96.0f;
  /** The height of the on-screen keyboard an instrument gets along the bottom. */
  static constexpr float kKeyboardHeight = 64.0f;

  /** Closed with a key still down. Nobody else can end that note. */
  ~GenericEditor() override {
    if (keyboard_) keyboard_->allNotesOff();
  }

  /**
   * [main-thread] A row for each of `numParams` parameters: a switch for two
   * steps, a combo box for named steps, otherwise a slider with a value box to
   * type into. Grouped parameters go into open sections below the ungrouped
   * rows, and an instrument (`host.noteOn` set) gets a keyboard. Starts 360
   * wide and preferredHeight() tall.
   *
   * `params` is borrowed -- the attachments keep references into it -- and must
   * outlive the editor; `host` is copied.
   */
  GenericEditor(const ParamInfo* params, int numParams, EditorHost host, Font font)
      : params_(params), numParams_(numParams < 0 ? 0 : numParams), host_(std::move(host)) {
    setFont(font);
    // A layout container, and nothing else. Announcing it puts an unnamed
    // level between a reader and every control in the plugin -- which the user
    // then has to walk down through before they reach anything at all.
    setAccessibilityIgnored(true);

    // Before any row is built, because a row's PARENT depends on the answer.
    groups_ = collectGroups(params_, numParams_);
    if (groups_.count > 0) {
      panel_.setFont(font);
      for (int g = 0; g < groups_.count; ++g) {
        // No font: a section body draws nothing at all. It is a parent and a
        // name in the accessible tree, and the rows inside it carry their own.
        bodies_.push_back(std::unique_ptr<RowHolder>(new RowHolder(groups_.names[g])));
      }
    }

    rows_.reserve((size_t) numParams_);
    for (int i = 0; i < numParams_; ++i) {
      auto row = std::make_unique<Row>();
      const ParamInfo& p = params_[i];
      // -1 for a parameter that declares no group, which is the ordinary case
      // and stays an ordinary row at the top.
      const int group = groups_.indexOf(p.group);
      Component* parent =
          group >= 0 ? (Component*) bodies_[(size_t) group].get() : (Component*) this;
      row->name = std::make_unique<Label>(p.label, Justify::Left);
      row->name->setFont(font);
      // Ignored for a reader: the control beside it carries the same name, and
      // announcing both means hearing every parameter twice.
      row->name->setAccessibilityIgnored(true);
      parent->addChild(row->name.get());

      // A stepped parameter with names is a choice, not a slider. Drawing it
      // as one would ask a user to find "Bandpass" by dragging.
      const bool named = p.stepCount > 1 && p.valueNames != nullptr && p.numValueNames > 0;
      // ...and a choice between exactly TWO things is a switch, not a list.
      const bool binary = p.stepCount == 2;
      if (binary) {
        row->button = std::make_unique<Button>(p.label);
        row->button->setFont(font);
        parent->addChild(row->button.get());
        row->buttonAttach =
            std::make_unique<ButtonAttachment>(*row->button, p, i, host_);
      } else if (named) {
        row->combo = std::make_unique<ComboBox>();
        row->combo->setFont(font);
        parent->addChild(row->combo.get());
        // Forwarded, not handled. A drop-down is a top-level window and this
        // editor is a Component: whatever owns a window subscribes, and where
        // nobody does the box cycles as it always did.
        row->combo->onOpenMenu = [this](ComboBox& box) {
          if (onOpenComboMenu) onOpenComboMenu(box);
          else box.setSelectedIndex((box.selectedIndex() + 1) %
                                    (int) (box.items().empty() ? 1 : box.items().size()));
        };
        row->combo->setAccessibleName(p.label);
        row->comboAttach =
            std::make_unique<ComboAttachment>(*row->combo, p, i, host_);
      } else {
        row->slider = std::make_unique<Slider>(Slider::Style::LinearHorizontal);
        parent->addChild(row->slider.get());
        // A ValueBox rather than a Label: the number under a knob was there to
        // be READ and not used, and a 66 dB range across two hundred pixels
        // cannot be dragged to the tenth of a decibel somebody asked for.
        row->value = std::make_unique<ValueBox>();
        row->value->setFont(font);
        parent->addChild(row->value.get());
        row->attach = std::make_unique<SliderAttachment>(*row->slider, p, i, host_);
        // Named for a screen reader, from the SAME label drawn beside it. A
        // knob with no accessible name is announced as "slider, -6.0 dB" with
        // no way to know which slider, which is a list of numbers rather than
        // an interface.
        row->slider->setAccessibleName(p.label);
        ValueBox* valueBox = row->value.get();
        Slider* slider = row->slider.get();
        row->attach->onDisplayChanged = [valueBox, slider](const std::string& t) {
          valueBox->setText(t);
          // The same text to both, from one place. A reader announcing a
          // different number from the displayed one is worse than one
          // announcing nothing.
          slider->setAccessibleValueText(t);
        };
        SliderAttachment* attach = row->attach.get();
        row->value->onTextEntered = [attach](const std::string& typed) {
          return attach->setFromText(typed);
        };
        if (p.readOnly) row->value->setEnabled(false); // read, not typed into
        row->attach->sync();
      }
      // Right-click reaches the host's menu, from whichever control this row
      // ended up with. Wired here rather than in the two branches above so a
      // control added later cannot quietly miss it.
      Widget* control = row->slider   ? (Widget*) row->slider.get()
                        : row->combo  ? (Widget*) row->combo.get()
                                      : (Widget*) row->button.get();
      if (control) {
        EditorHost* h = &host_;
        control->onContextMenu = [h, i](const MouseEvent& e) {
          if (h->showContextMenu)
            h->showContextMenu(i, (int) e.rootPosition.x, (int) e.rootPosition.y);
        };
      }

      Row* raw = row.get();
      rows_.push_back(std::move(row));
      if (group >= 0) bodies_[(size_t) group]->add(raw);
      else ungrouped_.push_back(raw);
    }

    // The panel joins the children AFTER the ungrouped rows, and the order is
    // the whole point of doing it here rather than above.
    //
    // Child order is reading order: it is what a screen reader walks and what
    // Tab follows. Added before the rows -- which is where this was first
    // written, because that is where the bodies are made -- the tree read
    // Filter, Envelope, THEN the two ungrouped controls sitting at the very top
    // of the window. A reader was told about a filter section before the input
    // knob above it, and Tab jumped down the window and back up.
    //
    // Measured rather than reasoned about: the probe printed each node's screen
    // y beside its position in the tree, and 12 and 46 came last.
    if (groups_.count > 0) {
      addChild(&panel_);
      // Sections in table order, every one open. See the class comment for why
      // open rather than collapsed.
      for (int g = 0; g < groups_.count; ++g)
        panel_.addSection(groups_.names[g], bodies_[(size_t) g].get(),
                          bodies_[(size_t) g]->preferredHeight(), /*open=*/true);
    }

    // An instrument gets a keyboard. A synth with none cannot be auditioned
    // until a controller is plugged in and mapped, which is a barrier in
    // exactly the first thirty seconds someone spends with a plugin.
    if (host_.noteOn) {
      keyboard_ = std::make_unique<MidiKeyboard>();
      addChild(keyboard_.get());
      MidiKeyboard* kb = keyboard_.get();
      EditorHost* h = &host_;
      keyboard_->onNoteOn = [h](int note, float velocity) {
        if (h->noteOn) h->noteOn(note, velocity);
      };
      keyboard_->onNoteOff = [h](int note) {
        if (h->noteOff) h->noteOff(note);
      };
      (void) kb;
    }

    setSize(360.0f, preferredHeight());
  }

  /**
   * Grows and SHRINKS as sections close, which is the point of closing one.
   *
   * The Viewport above this asks every frame during a transition, so the scroll
   * bar tracks the section rather than arriving after it.
   */
  float preferredHeight() const {
    const int flat = groups_.count > 0 ? (int) ungrouped_.size()
                                       : (numParams_ > 0 ? numParams_ : 1);
    return kPadding * 2.0f + (float) flat * kRowHeight +
           (groups_.count > 0 ? panel_.preferredHeight() : 0.0f) +
           (keyboard_ && !keyboardDocked_ ? kKeyboardHeight + kPadding : 0.0f);
  }

  /**
   * Hand the keyboard to whatever holds this editor, to keep in view.
   *
   * Under the rows it scrolls with them, and an instrument with more controls
   * than the window is tall has its keyboard below the fold: there, and found
   * by nobody. The window docks it along its own bottom edge instead, outside
   * the scrolling area. This editor keeps owning it -- keyboard() still finds
   * it -- and lays out without it. Null on an effect.
   */
  MidiKeyboard* dockKeyboard() {
    if (keyboard_ && !keyboardDocked_) {
      removeChild(keyboard_.get());
      keyboardDocked_ = true;
    }
    return keyboard_.get();
  }

  /**
   * Advance the section animations. Handed the window's clock rather than
   * reading one, same as everything else here that moves over time.
   *
   * Returns whether anything moved, so a still editor costs no repaint -- and
   * the caller uses it to know when to re-ask preferredHeight().
   */
  bool tickAnimations(double now) {
    if (groups_.count == 0) return false;
    panel_.setInputClock(now);
    return panel_.tick(now);
  }

  /** The sections, for a plugin that wants to collapse one at startup or a
   *  test that wants to know what the user is looking at. Null when the
   *  parameter table declares no groups. */
  ConcertinaPanel* sections() { return groups_.count > 0 ? &panel_ : nullptr; }

  /** The slider of parameter `index`, or null for one shown as a switch or a
   *  list. For what scrolls this editor by dragging, which must leave them
   *  their drags. */
  Slider* slider(int index) {
    return index >= 0 && index < (int) rows_.size() ? rows_[(size_t) index]->slider.get() : nullptr;
  }

  /** Null on an effect. Exposed so a wrapper can light keys the DSP is
   *  sounding, which is the answer to "is it even receiving MIDI". */
  MidiKeyboard* keyboard() { return keyboard_.get(); }

  /** Set by whatever owns a window, so a stepped parameter drops down a real
   *  menu instead of cycling. The box passed in knows its own items, its own
   *  selection and its own bounds; the handler supplies the window. */
  std::function<void(ComboBox&)> onOpenComboMenu;

  /** Pull every value from the host. Called on the UI tick so the editor
   *  follows automation, preset loads and host undo. */
  void sync() {
    for (auto& row : rows_) {
      if (row->attach) row->attach->sync();
      if (row->comboAttach) row->comboAttach->sync();
      if (row->buttonAttach) row->buttonAttach->sync();
    }
  }

  /**
   * The PLAIN value row `index` is currently showing.
   *
   * Read off the widget, not off the host. That is the whole point: a test
   * asking whether the editor followed a change has to look at the control, or
   * it is checking the value it set itself.
   */
  float parameterValueShown(int index) const {
    if (index < 0 || index >= (int) rows_.size() || !params_) return 0.0f;
    const Row& row = *rows_[(size_t) index];
    if (row.slider) return (float) toPlainValue(params_[index], row.slider->value());
    if (row.combo) return stepValueOf(params_[index], row.combo->selectedIndex());
    if (row.button)
      return row.button->isToggled() ? params_[index].maxValue : params_[index].minValue;
    return 0.0f;
  }

  void paint(Graphics& g) override {
    g.fillAll(lookAndFeel().background());
  }

  /**
   * Laid out with FlexBox rather than by hand.
   *
   * The old version was four lines of subtraction per row, and it is what the
   * layout engine was written for: `w - controlX - kValueWidth - kPadding * 2`
   * is correct exactly once and wrong after any change to any of the four
   * numbers in it. A row is a label of a fixed width, a control that takes what
   * is left, and a readout of a fixed width -- which is what the code below now
   * says.
   */
  void resized() override {
    const float w = localBounds().w;
    if (keyboard_ && !keyboardDocked_) {
      // Along the bottom, full width, where every soft synth puts one.
      keyboard_->setBounds({kPadding, localBounds().h - kKeyboardHeight - kPadding,
                            w - kPadding * 2.0f, kKeyboardHeight});
    }
    // Ungrouped rows first. With no groups declared this is every row and the
    // layout is the one this editor always had.
    const std::vector<Row*>& flat = groups_.count > 0 ? ungrouped_ : allRows();
    for (size_t i = 0; i < flat.size(); ++i)
      layoutRow(*flat[i], Rect(kPadding, kPadding + (float) i * kRowHeight,
                               w - kPadding * 2.0f, kRowHeight - 6.0f));

    if (groups_.count > 0) {
      const float top = kPadding + (float) ungrouped_.size() * kRowHeight;
      panel_.setBounds({kPadding, top, w - kPadding * 2.0f, panel_.preferredHeight()});
    }
  }

private:
  /** One parameter's row, owning its controls: always the name label, then
   *  exactly one of a switch (two steps), a combo box (named steps) or a
   *  slider with a ValueBox -- each with the attachment that binds it to the
   *  parameter. The pointers that are not used stay null. */
  struct Row {
    std::unique_ptr<Label> name;
    std::unique_ptr<ValueBox> value;
    std::unique_ptr<Slider> slider;
    std::unique_ptr<ComboBox> combo;
    std::unique_ptr<Button> button;
    std::unique_ptr<SliderAttachment> attach;
    std::unique_ptr<ComboAttachment> comboAttach;
    std::unique_ptr<ButtonAttachment> buttonAttach;
  };

  /**
   * One row, into whatever rectangle it was given.
   *
   * Pulled out of resized() unchanged when sections arrived: a row inside a
   * section is the same row, and two copies of this that could drift apart
   * would mean a grouped editor slowly stopping looking like a flat one.
   */
  static void layoutRow(Row& row, const Rect& area) {
    FlexBox flex;
    flex.direction = FlexBox::Direction::Row;
    flex.alignItems = AlignItems::Stretch;
    flex.add(FlexItem(row.name.get()).withWidth(kLabelWidth).withShrink(0.0f));
    flex.add(FlexItem::spacer(8.0f));
    if (row.button) {
      // A switch does not need the whole row: a button as wide as a slider
      // reads as a banner rather than as something to press. Left-aligned at a
      // fixed width, with the rest of the row left empty.
      flex.add(FlexItem(row.button.get()).withWidth(kSwitchWidth).withShrink(0.0f)
                   .withMargin(Margin(2.0f, 0.0f)));
      flex.add(FlexItem::spacer(0.0f).withGrow(1.0f));
    } else if (row.combo) {
      // A combo box takes the whole remainder and is inset a little
      // vertically, which is the one thing a row does differently.
      flex.add(FlexItem(row.combo.get()).withGrow(1.0f).withMargin(Margin(2.0f, 0.0f)));
    } else {
      // A minimum of 20 so a very narrow editor still leaves something to
      // grab, rather than a track of no width that cannot be dragged.
      flex.add(FlexItem(row.slider.get()).withGrow(1.0f).withMinWidth(20.0f));
      flex.add(FlexItem::spacer(kPadding));
      flex.add(FlexItem(row.value.get()).withWidth(kValueWidth).withShrink(0.0f));
    }
    flex.performLayout(area);
  }

  /**
   * The body of one section.
   *
   * It owns no rows -- GenericEditor owns every Row and this holds borrowed
   * pointers, because two owners of the same widget is the bug that outlives
   * whoever wrote it.
   *
   * It IS announced, with the group's name and the Group role. The panel paints
   * its headers rather than making them components, so without this the
   * grouping would exist for the eye and not for a reader, and a reader would
   * hear forty controls in a row exactly as before.
   */
  class RowHolder : public Component {
  public:
    explicit RowHolder(const char* name) : name_(name ? name : "") {}

    void add(Row* row) { rows_.push_back(row); }

    float preferredHeight() const { return (float) rows_.size() * kRowHeight + 4.0f; }

    void resized() override {
      for (size_t i = 0; i < rows_.size(); ++i)
        layoutRow(*rows_[i],
                  Rect(0.0f, (float) i * kRowHeight, localBounds().w, kRowHeight - 6.0f));
    }

    AccessibleInfo accessibleInfo() const override {
      AccessibleInfo info;
      info.role = AccessibleRole::Group;
      info.name = name_;
      return info;
    }

  private:
    std::string name_;
    std::vector<Row*> rows_;
  };

  /** Every row as borrowed pointers, for the ungrouped path where "the flat
   *  list" and "all of them" are the same list. */
  const std::vector<Row*>& allRows() const {
    if (allRows_.size() != rows_.size()) {
      allRows_.clear();
      for (const auto& row : rows_) allRows_.push_back(row.get());
    }
    return allRows_;
  }

  std::unique_ptr<MidiKeyboard> keyboard_;
  /** dockKeyboard() has given the keyboard to the window. */
  bool keyboardDocked_ = false;
  const ParamInfo* params_;
  int numParams_;
  EditorHost host_;
  std::vector<std::unique_ptr<Row>> rows_;

  GroupTable groups_;
  ConcertinaPanel panel_;
  std::vector<std::unique_ptr<RowHolder>> bodies_;
  std::vector<Row*> ungrouped_;
  mutable std::vector<Row*> allRows_;
};

/**
 * A plugin's OWN native editor -- the reference's AudioProcessorEditor.
 *
 * GenericEditor is what a plugin gets when it says nothing. A plugin that
 * wants a face of its own derives from this, builds it from the same widgets,
 * and hands it over from its DSP:
 *
 *   std::unique_ptr<gfx::AudioProcessorEditor> createEditor(const gfx::EditorHost& host);
 *
 * [main-thread], called each time a host opens the editor. NativeEditor puts
 * the result in its window instead of the generic one -- with the same clock,
 * tooltips, resize border and drop-down menus -- and destroys it when the host
 * closes the window. The DSP outlives every editor it makes, so the editor may
 * keep a reference to it, as the reference's editor keeps one to its
 * processor; anything it hands the audio thread still crosses by atomics.
 *
 * Its window opens at SONORE_UI_WIDTH x SONORE_UI_HEIGHT, which the plugin's
 * source defines before <sonore/formats.h> (700 x 420 when it does not): a host
 * asks for the size before there is an editor. The editor is then sized to the
 * window, so a setSize() in its constructor matters only where there is none.
 *
 * It is a Widget and nothing more, so it renders into a Bitmap with no window
 * at all: createEditor() with four lambdas for a host, paintTree() into a
 * Graphics, and the pixels are there to check.
 */
class AudioProcessorEditor : public Widget {
public:
  /**
   * [main-thread] One UI frame (33 ms; on a phone its screen's own, 60 or 120
   * a second), before the repaint: follow the host -- automation, a preset it
   * loaded, its undo. `now` is seconds on the window's clock, the same one the
   * generic editor animates by.
   */
  virtual void editorTick(double now) { (void) now; }

  /**
   * Set by the window around the editor: drop `box`'s list down as a real menu
   * anchored under it. Empty with no window (a test, a headless render), and
   * openComboMenu() then steps the box to its next item, as GenericEditor does.
   */
  std::function<void(ComboBox&)> onOpenComboMenu;

  /** What a ComboBox in this editor should do with its onOpenMenu:
   *  box.onOpenMenu = [this](ComboBox& b) { openComboMenu(b); }. */
  void openComboMenu(ComboBox& box) {
    if (onOpenComboMenu) {
      onOpenComboMenu(box);
      return;
    }
    const int n = (int) box.items().size();
    if (n > 0) box.setSelectedIndex((box.selectedIndex() + 1) % n);
  }

  /**
   * [main-thread] The window this editor is shown in, as the platform knows it:
   * an HWND, an NSView, an X Window in a pointer, a UIView on iOS. (Android has
   * one surface and no window for each editor: only what tells them apart.) It
   * is what OpenGLContext::attachTo, MetalContext::attachTo,
   * HWNDComponent::setParentWindow, NSViewComponent::setParentView and
   * XEmbedComponent::setParentWindow want.
   *
   * Null in the constructor, where there is no window yet, in the destructor,
   * where there is none any more, and with no window at all (a test, a headless
   * render). So attach from editorTick, the first time that it is not null.
   * What is attached needs no undoing before the window closes: each of those
   * hears of that itself.
   */
  void* nativeWindow() const { return onNativeWindow ? onNativeWindow() : nullptr; }

  /** Set by the window around the editor: what nativeWindow() answers. Asked
   *  each time, since a host may take its window away with the editor in it. */
  std::function<void*()> onNativeWindow;
};

} // namespace gfx
} // namespace sonore
