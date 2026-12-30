// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: plugin state: AudioProcessorValueTreeState over the SDK's
// parameters, PluginHostType, the plugin list and its component, and LADSPA
// hosting.
//
//   plugin_state_test <path to the ladspa_gain_plugin library>
//
// The LADSPA library is built from tests/ladspa_gain_plugin.cpp -- a .dll on
// Windows, a .so elsewhere -- because no machine this runs on can be assumed
// to have a LADSPA plugin, and the ones a Linux machine has are not ones the
// test can know the arithmetic of.
#include <sonore/gfx/plugin_list.h>
#include <sonore/gfx/system_font.h>
#include <sonore/gfx/value_tree_state_attachments.h>
#include <sonore/host.h>
#include <sonore/plugin_cache.h>
#include <sonore/plugin_host_type.h>
#include <sonore/process.h>
#include <sonore/user_settings.h>
#include <sonore/value_tree_state.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "temp_path.h"

using namespace sonore;

static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
}

static bool approx(double a, double b, double tolerance = 1e-5) { return std::fabs(a - b) <= tolerance; }

// ── A layout of every kind ─────────────────────────────────────────────────────

static AudioProcessorValueTreeState::ParameterLayout makeLayout() {
  using Attributes = RangedAudioParameter::Attributes;
  AudioProcessorValueTreeState::ParameterLayout layout;
  layout.add(std::make_unique<AudioParameterFloat>(
      ParameterID{"gain", 1}, "Gain", NormalisableRange<float>(-60.0f, 12.0f, 0.1f), 0.0f,
      Attributes().withLabel("dB")));
  layout.add(std::make_unique<AudioParameterInt>("voices", "Voices", 1, 16, 8),
             std::make_unique<AudioParameterBool>("bypass", "Bypass", false),
             std::make_unique<AudioParameterChoice>("mode", "Mode",
                                                    std::vector<std::string>{"Clean", "Warm", "Hot"}, 1));
  NormalisableRange<float> cutoff(20.0f, 20000.0f);
  cutoff.setSkewForCentre(1000.0f);
  layout.add(std::make_unique<AudioProcessorParameterGroup>(
      "filter", "Filter", "|",
      std::make_unique<AudioParameterFloat>("cutoff", "Cutoff", cutoff, 1000.0f,
                                            Attributes().withLabel("Hz")),
      std::make_unique<AudioParameterFloat>("res", "Resonance", 0.0f, 1.0f, 0.25f)));
  return layout;
}

enum { kGain = 0, kVoices, kBypass, kMode, kCutoff, kRes, kCount };

/** A listener that remembers what it heard. */
struct Recorder : AudioProcessorValueTreeState::Listener {
  std::vector<std::pair<std::string, float>> heard;
  void parameterChanged(const std::string& id, float v) override { heard.push_back({id, v}); }
};

/** A stand-in for a wrapper: the real parameters, and everything sent to them. */
struct FakeHost {
  float values[kCount] = {};
  std::vector<std::string> log;
  AudioProcessorValueTreeState::HostLink link() {
    AudioProcessorValueTreeState::HostLink l;
    l.getParameter = [this](int i) { return values[i]; };
    l.setParameter = [this](int i, float v) {
      values[i] = v;
      char text[48];
      std::snprintf(text, sizeof(text), "S%d=%g", i, (double) v);
      log.push_back(text);
    };
    l.beginGesture = [this](int i) { log.push_back("B" + std::to_string(i)); };
    l.endGesture = [this](int i) { log.push_back("E" + std::to_string(i)); };
    return l;
  }
  int count(const std::string& entry) const {
    int n = 0;
    for (const auto& e : log) n += e == entry ? 1 : 0;
    return n;
  }
};

/** Shaped as a generated DSP is -- process(io, p), saveState, loadState -- and
 *  driven the way the wrappers drive one, to show the APVTS sits where a
 *  ported processor's would. */
struct PortedDsp {
  AudioProcessorValueTreeState apvts{nullptr, "PARAMETERS", makeLayout()};
  std::atomic<float>* gain = apvts.getRawParameterValue("gain");
  std::atomic<float>* bypass = apvts.getRawParameterValue("bypass");

  void process(AudioBlock<float>& io, const float* p) {
    apvts.updateFromHost(p, kCount); // [audio-thread] the one write it makes
    const float g = bypass->load() >= 0.5f ? 1.0f : std::pow(10.0f, gain->load() / 20.0f);
    for (size_t c = 0; c < io.getNumChannels(); ++c)
      for (size_t i = 0; i < io.getNumSamples(); ++i) io.getChannelPointer(c)[i] *= g;
  }
  void saveState(StateBag& bag) const { bag = apvts.copyState(); }
  void loadState(const StateBag& bag) { apvts.replaceState(bag); }
};

static void testValueTreeState() {
  std::printf("\n-- AudioProcessorValueTreeState --\n");
  char msg[256];
  UndoHistory history;
  AudioProcessorValueTreeState apvts(&history, "PARAMETERS", makeLayout());

  // ── Layout to parameters ──
  check(apvts.numParameters() == kCount, "six parameters, groups flattened in order");
  const ParamInfo* t = apvts.parameterInfos();
  check(t && std::strcmp(t[kGain].id, "gain") == 0 && std::strcmp(t[kRes].id, "res") == 0,
        "the table is in layout order: p[0] is gain, p[5] is the group's last");
  check(t[kGain].minValue == -60.0f && t[kGain].maxValue == 12.0f && t[kGain].defaultValue == 0.0f &&
            std::strcmp(t[kGain].unit, "dB") == 0 && t[kGain].stepCount == 0,
        "a float: range, default and unit carried, continuous");
  check(t[kVoices].stepCount == 16 && t[kVoices].minValue == 1.0f && t[kVoices].defaultValue == 8.0f,
        "an int: sixteen steps from 1, default 8");
  check(t[kBypass].stepCount == 2 && paramValueName(t[kBypass], 0) &&
            std::strcmp(paramValueName(t[kBypass], 1), "On") == 0,
        "a bool: two steps named Off and On");
  check(t[kMode].stepCount == 3 && isNamedChoice(t[kMode]) &&
            std::strcmp(paramValueName(t[kMode], 2), "Hot") == 0 && t[kMode].defaultValue == 1.0f,
        "a choice: three named steps, default the second");
  check(t[kCutoff].group && std::strcmp(t[kCutoff].group, "Filter") == 0 && !t[kGain].group,
        "the group's name becomes ParamInfo::group; ungrouped stays null");
  std::snprintf(msg, sizeof(msg), "skewForCentre carries over: 1 kHz at %.4f of the travel",
                toNormalisedValue(t[kCutoff], 1000.0));
  check(approx(toNormalisedValue(t[kCutoff], 1000.0), 0.5, 1e-4), msg);
  check(apvts.layoutProblem() == nullptr, "the layout passes every ParamInfo rule");
  check(apvts.tableMismatch(t, kCount) == nullptr, "and matches its own table");
  ParamInfo swapped[kCount];
  for (int i = 0; i < kCount; ++i) swapped[i] = t[i];
  std::swap(swapped[0], swapped[1]);
  check(apvts.tableMismatch(swapped, kCount) != nullptr, "a table in another order is refused");

  PluginDescriptor desc;
  desc.id = "com.sonorie.test.state";
  desc.name = "State";
  desc.vendor = "Sonorie";
  desc.params = t;
  desc.numParams = apvts.numParameters();
  check(descriptorProblem(desc) == nullptr, "a PluginDescriptor pointing at the table is valid");

  {
    AudioProcessorValueTreeState::ParameterLayout bad;
    bad.add(std::make_unique<AudioParameterFloat>(
        "sym", "Sym", NormalisableRange<float>(-1.0f, 1.0f, 0.0f, 0.5f, true), 0.0f));
    AudioProcessorValueTreeState odd(nullptr, "X", std::move(bad));
    check(odd.layoutProblem() != nullptr, "a symmetric skew is reported, not drawn linear in silence");
    AudioProcessorValueTreeState::ParameterLayout dup(
        std::make_unique<AudioParameterBool>("a", "A", false),
        std::make_unique<AudioParameterBool>("a", "A again", true));
    AudioProcessorValueTreeState twice(nullptr, "X", std::move(dup));
    int which = -1;
    check(twice.layoutProblem(&which) != nullptr && which == 1, "a duplicate id is reported, at the second");
  }

  // ── Text conversion, through the functions the wrappers use ──
  RangedAudioParameter* gainParam = apvts.getParameter("gain");
  RangedAudioParameter* modeParam = apvts.getParameter("mode");
  RangedAudioParameter* bypassParam = apvts.getParameter("bypass");
  std::snprintf(msg, sizeof(msg), "gain reads \"%s\" at -6 dB", gainParam->getText(gainParam->convertTo0to1(-6.0f), 64).c_str());
  check(gainParam->getText(gainParam->convertTo0to1(-6.0f), 64) == "-6.0 dB", msg);
  check(modeParam->getCurrentValueAsText() == "Warm" && bypassParam->getCurrentValueAsText() == "Off",
        "a choice and a bool read as their names");
  {
    // A length cut never splits a UTF-8 character. "Gain é" is 7 bytes, the
    // é two of them; cut at 6 it kept the é's first byte, which no host can
    // show and the next decoder refuses. A choice's step names go through
    // the same cut: "−6" starts with a three-byte minus sign.
    AudioParameterBool accented("accented", "Gain \xC3\xA9", false);
    AudioParameterChoice minus("minus", "Minus", std::vector<std::string>{"\xE2\x88\x92" "6", "0"}, 0);
    const std::string six = accented.getName(6), seven = accented.getName(7);
    const std::string two = minus.getText(0.0f, 2), four = minus.getText(0.0f, 4);
    std::snprintf(msg, sizeof(msg),
                  "a cut ends before a character it would split (name at 6 is %u bytes, at 7 %u; "
                  "\"-6\" at 2 is %u bytes, at 4 %u)",
                  (unsigned) six.size(), (unsigned) seven.size(), (unsigned) two.size(), (unsigned) four.size());
    check(six == "Gain " && seven == "Gain \xC3\xA9" && two.empty() && four == "\xE2\x88\x92" "6", msg);
  }
  check(approx(modeParam->getValueForText("hot"), 1.0) &&
            approx(gainParam->convertFrom0to1(gainParam->getValueForText("-12 dB")), -12.0),
        "text parses back: a choice by name, a number with its unit");
  check(approx(gainParam->getValueForText("12abc"), gainParam->getValue()),
        "text that is not a value moves nothing");
  check(gainParam->getNumSteps() == 721 && apvts.getParameter("voices")->getNumSteps() == 16 &&
            apvts.getParameter("res")->getNumSteps() == 0x7fffffff,
        "getNumSteps: an interval's positions, an int's range, continuous");

  // ── Raw atomics follow setValue ──
  std::atomic<float>* raw = apvts.getRawParameterValue("gain");
  check(raw && raw->load() == 0.0f, "getRawParameterValue is the default before anything moves");
  gainParam->setValueNotifyingHost(gainParam->convertTo0to1(-6.04f));
  std::snprintf(msg, sizeof(msg), "setValueNotifyingHost(-6.04 dB) lands on the 0.1 interval: %.4f",
                (double) raw->load());
  check(approx(raw->load(), -6.0, 1e-4), msg);
  auto* voices = static_cast<AudioParameterInt*>(apvts.getParameter("voices"));
  *voices = 40;
  check(voices->get() == 16 && apvts.getRawParameterValue("voices")->load() == 16.0f,
        "an int assigned past its range is clamped, in the atomic too");
  auto* mode = static_cast<AudioParameterChoice*>(modeParam);
  *mode = 2;
  check(mode->getIndex() == 2 && mode->getCurrentChoiceName() == "Hot", "a choice assigned by index");
  check(apvts.getRawParameterValue("nope") == nullptr, "an unknown id has no atomic");

  // ── Listeners ──
  Recorder rec;
  apvts.addParameterListener("gain", &rec);
  gainParam->setValueNotifyingHost(gainParam->convertTo0to1(-3.0f));
  check(rec.heard.size() == 1 && rec.heard[0].first == "gain" && approx(rec.heard[0].second, -3.0, 1e-4),
        "a listener hears the plain value, once");
  gainParam->setValueNotifyingHost(gainParam->convertTo0to1(-3.0f));
  check(rec.heard.size() == 1, "setting the same value again is not a change");

  // From the audio side: stored at once, heard only when the message thread asks.
  float block[kCount] = {-9.0f, 4.0f, 1.0f, 0.0f, 440.0f, 0.5f};
  apvts.updateFromHost(block, kCount);
  check(approx(raw->load(), -9.0) && apvts.getRawParameterValue("bypass")->load() == 1.0f,
        "updateFromHost stores the block's values in the atomics");
  check(rec.heard.size() == 1, "and calls no listener on the audio thread");
  apvts.dispatchPendingChanges();
  check(rec.heard.size() == 2 && approx(rec.heard[1].second, -9.0),
        "dispatchPendingChanges delivers it on the message thread");
  apvts.dispatchPendingChanges();
  check(rec.heard.size() == 2, "and only once");

  // A real second thread writing while this one dispatches: the audio side
  // never waits, and the last value written is the one that stays.
  {
    std::atomic<bool> go{true};
    std::thread audio([&] {
      float p[kCount] = {0.0f, 4.0f, 0.0f, 0.0f, 440.0f, 0.5f};
      for (int n = 0; n < 20000; ++n) {
        p[kGain] = (float) (n % 600) * -0.1f;
        apvts.updateFromHost(p, kCount);
      }
      p[kGain] = -1.5f;
      apvts.updateFromHost(p, kCount);
      go = false;
    });
    while (go) apvts.dispatchPendingChanges();
    audio.join();
    apvts.dispatchPendingChanges();
    check(approx(raw->load(), -1.5) && approx(rec.heard.back().second, -1.5),
          "a concurrent audio thread: the last block's value is the one held and heard");
  }
  apvts.removeParameterListener("gain", &rec);
  const size_t heardBefore = rec.heard.size();
  gainParam->setValueNotifyingHost(gainParam->convertTo0to1(-20.0f));
  check(rec.heard.size() == heardBefore, "a removed listener hears nothing");

  // ── The host link ──
  FakeHost host;
  for (int i = 0; i < kCount; ++i) host.values[i] = apvts.parameterAt(i)->rawValue().load();
  apvts.connectToHost(host.link());
  gainParam->beginChangeGesture();
  gainParam->setValueNotifyingHost(gainParam->convertTo0to1(-10.0f));
  gainParam->endChangeGesture();
  check(host.log.size() == 3 && host.log[0] == "B0" && host.log[1] == "S0=-10" && host.log[2] == "E0",
        "an edit reaches the host bracketed: begin, set, end");
  host.values[kRes] = 0.75f;
  apvts.syncFromHost();
  check(approx(apvts.getRawParameterValue("res")->load(), 0.75), "syncFromHost reads automation back");

  // ── Attachments ──
  std::printf("\n-- attachments --\n");
  *mode = 2;
  static_cast<AudioParameterBool&>(*bypassParam) = false;
  history.reset("");
  apvts.replaceState(apvts.copyState()); // a clean undo history from here
  host.log.clear();
  gfx::Component root;
  root.setBounds({0.0f, 0.0f, 400.0f, 200.0f});
  gfx::Slider slider(gfx::Slider::Style::LinearHorizontal);
  slider.setBounds({0.0f, 0.0f, 214.0f, 30.0f}); // a 200-pixel track
  gfx::Button button;
  button.setBounds({0.0f, 40.0f, 80.0f, 30.0f});
  gfx::ComboBox combo;
  combo.setBounds({0.0f, 80.0f, 120.0f, 30.0f});
  root.addChild(&slider);
  root.addChild(&button);
  root.addChild(&combo);
  {
    AudioProcessorValueTreeState::SliderAttachment sa(apvts, "gain", slider);
    AudioProcessorValueTreeState::ButtonAttachment ba(apvts, "bypass", button);
    AudioProcessorValueTreeState::ComboBoxAttachment ca(apvts, "mode", combo);
    AudioProcessorValueTreeState::SliderAttachment missing(apvts, "no-such", slider);
    check(sa.isBound() && ba.isBound() && ca.isBound() && !missing.isBound(),
          "three attachments bound; an unknown id binds nothing");
    std::snprintf(msg, sizeof(msg), "the slider starts where gain is: %.4f", (double) slider.value());
    check(approx(slider.value(), gainParam->getValue(), 1e-5), msg);
    check(combo.selectedText() == "Hot" && button.isToggled() == false,
          "the combo shows the choice's name, the button the bool");

    // Parameters move widgets -- at once, through the listener, with no tick.
    gainParam->setValueNotifyingHost(gainParam->convertTo0to1(0.0f));
    check(approx(slider.value(), gainParam->convertTo0to1(0.0f)), "a parameter change moves the slider");
    *mode = 0;
    check(combo.selectedIndex() == 0, "and the combo");
    static_cast<AudioParameterBool&>(*bypassParam) = true;
    check(button.isToggled() && button.label() == "On", "and the toggle, labelled with the state's name");
    static_cast<AudioParameterBool&>(*bypassParam) = false;

    // Widgets move parameters, with gestures. A real drag through the router.
    const size_t stepsBefore = history.size();
    host.log.clear();
    gfx::MouseRouter router(root);
    router.mouseDown({107.0f, 15.0f}); // the middle of the track
    router.mouseMove({157.0f, 15.0f}); // three quarters
    router.mouseUp({157.0f, 15.0f});
    const float dragged = apvts.getRawParameterValue("gain")->load();
    std::snprintf(msg, sizeof(msg), "a drag to three quarters sets gain to %.2f dB", (double) dragged);
    check(approx(dragged, gainParam->convertFrom0to1(0.75f), 0.051), msg);
    check(host.count("B0") == 1 && host.count("E0") == 1 && host.log.front() == "B0" &&
              host.log.back() == "E0" && host.log.size() >= 4,
          "the drag reached the host as ONE gesture around its values");
    check(history.size() == stepsBefore + 1 && history.undoLabel() == "Gain",
          "and is one undo step, labelled with the parameter");

    router.mouseDown({40.0f, 55.0f});
    router.mouseUp({40.0f, 55.0f});
    check(bypassParam->getValue() == 1.0f && host.count("B2") == 1 && host.count("E2") == 1,
          "clicking the toggle sets the bool, bracketed");
    combo.setSelectedIndex(2);
    check(mode->getIndex() == 2 && host.count("B3") == 1, "choosing in the combo sets the choice, bracketed");

    const size_t stepsNow = history.size();
    apvts.beginGesture(kRes);
    apvts.endGesture(kRes);
    check(history.size() == stepsNow, "a gesture that changed nothing is not an undo step");

    // Undo walks back through the three, moving widgets and telling the host.
    host.log.clear();
    check(apvts.undo() && mode->getIndex() == 0 && combo.selectedIndex() == 0,
          "undo restores the choice, and the combo follows");
    check(host.count("B3") == 1 && host.count("E3") == 1 && host.values[kMode] == 0.0f,
          "the host hears the undo as an edit of its own");
    check(apvts.undo() && bypassParam->getValue() == 0.0f && !button.isToggled(), "undo again: the toggle");
    check(apvts.undo() && approx(gainParam->getValue(), gainParam->convertTo0to1(0.0f)) &&
              approx(slider.value(), gainParam->convertTo0to1(0.0f)),
          "and again: the drag, slider and all");
    check(apvts.redo() && approx(apvts.getRawParameterValue("gain")->load(), dragged), "redo puts the drag back");

    // Text typed into the SDK's own binding goes through the same gesture.
    host.log.clear();
    check(sa.binding() && sa.binding()->setFromText("-24 dB") &&
              approx(apvts.getRawParameterValue("gain")->load(), -24.0) && host.count("B0") == 1,
          "a typed value is one bracketed edit");

    // The non-parameter state, undoable as a step of its own.
    apvts.editState("load sample", [](StateBag& s) { s.setString("sample", "kick.wav"); });
    check(history.undoLabel() == "load sample", "editState records a labelled step");
    check(apvts.undo() && !apvts.state.has("sample"), "and undo takes the sample away again");
    apvts.redo();
  }
  check(!slider.onValueChange && !button.onToggle && !combo.onChange,
        "destroyed attachments leave the widgets inert, not dangling");

  // One widget moved from parameter to parameter, as a knob for the selected
  // band is: the new attachment is made before the old one goes. The old one
  // took the new one's wiring out on its way.
  {
    using State = AudioProcessorValueTreeState;
    gfx::Slider knob;
    gfx::Button toggle;
    gfx::ComboBox list;
    std::unique_ptr<State::SliderAttachment> sa(new State::SliderAttachment(apvts, "voices", knob));
    check((bool) knob.nextStep && knob.accessibleName() == "Voices", "a knob on a stepped parameter moves by its steps");
    sa.reset(new State::SliderAttachment(apvts, "res", knob));
    check((bool) knob.onValueChange && (bool) knob.onDragStart && (bool) knob.onDragEnd && !knob.nextStep,
          "moved to a continuous one in one line, it is wired to that one alone");
    check(knob.accessibleName() == "Resonance", "and a reader hears the new parameter's name");
    knob.setValue(0.75f);
    check(approx(apvts.getRawParameterValue("res")->load(), 0.75), "and turning it sets the new parameter");
    std::unique_ptr<State::ButtonAttachment> ba(new State::ButtonAttachment(apvts, "bypass", toggle));
    ba.reset(new State::ButtonAttachment(apvts, "bypass", toggle));
    toggle.setToggled(!toggle.isToggled());
    check((bool) toggle.onToggle && bypassParam->getValue() == (toggle.isToggled() ? 1.0f : 0.0f),
          "a button given a new attachment still sets its parameter");
    bypassParam->setValueNotifyingHost(0.0f);
    std::unique_ptr<State::ComboBoxAttachment> ca(new State::ComboBoxAttachment(apvts, "mode", list));
    ca = std::make_unique<State::ComboBoxAttachment>(apvts, "mode", list);
    list.setSelectedIndex(1);
    check((bool) list.onChange && mode->getIndex() == 1, "and so does a combo box");
    sa.reset(new State::SliderAttachment(apvts, "voices", knob));
    sa.reset();
    check(!knob.nextStep && !knob.onValueChange, "with no attachment left, nothing of the last one stays");
    *mode = 2;
  }

  // An attachment destroyed mid-drag -- the editor closed with the button
  // down. The release reaches nobody; the gesture used to stay open for good,
  // at the host and in the APVTS, and every later edit was folded into it:
  // no undo step was ever recorded again.
  {
    host.log.clear();
    const size_t stepsBefore = history.size();
    gfx::MouseRouter router(root);
    {
      AudioProcessorValueTreeState::SliderAttachment sa(apvts, "gain", slider);
      router.mouseDown({60.0f, 15.0f});
      router.mouseMove({90.0f, 15.0f});
    }
    router.mouseUp({90.0f, 15.0f});
    check(host.count("B0") == 1 && host.count("E0") == 1,
          "an attachment destroyed mid-drag closes the host's gesture it opened");
    check(apvts.canUndo() && history.size() == stepsBefore + 1, "and the drag is an undo step of its own");
    const float resBefore = apvts.getRawParameterValue("res")->load();
    apvts.setParameterValue(kRes, resBefore > 0.5f ? 0.1f : 0.9f);
    check(history.size() == stepsBefore + 2 && apvts.undo() &&
              apvts.getRawParameterValue("res")->load() == resBefore,
          "a later edit is still a step undo takes back");
  }

  // Undo takes back what the step changed, and nothing the host moved since:
  // automation on another control while the user turned this one, or a value
  // the host set. Each would otherwise go back to where it was when the step
  // was recorded, and reach the host as an edit -- which a DAW writing
  // automation records over the user's lane.
  {
    const float voicesBefore = apvts.getRawParameterValue("voices")->load();
    const float gainBefore = apvts.getRawParameterValue("gain")->load();
    const float gainAfter = gainBefore > -30.0f ? -40.0f : -20.0f;
    gainParam->beginChangeGesture();
    gainParam->setValueNotifyingHost(gainParam->convertTo0to1(gainAfter));
    host.values[kCutoff] = 5000.0f; // automation, mid-drag
    apvts.syncFromHost();
    gainParam->endChangeGesture();
    apvts.setParameterValue(kVoices, voicesBefore > 4.0f ? 2.0f : 12.0f); // a second step
    host.values[kCutoff] = 7000.0f; // and the host again
    host.values[kRes] = 0.125f;
    apvts.syncFromHost();
    host.log.clear();
    check(apvts.undo() && apvts.getRawParameterValue("voices")->load() == voicesBefore &&
              approx(apvts.getRawParameterValue("cutoff")->load(), 7000.0) &&
              approx(apvts.getRawParameterValue("res")->load(), 0.125) && host.count("B4") == 0 &&
              host.count("B5") == 0,
          "undoing Voices puts Voices back, leaves Cutoff and Resonance where the host put them, and "
          "sends the host nothing for them");
    host.values[kRes] = 0.375f;
    apvts.syncFromHost();
    check(apvts.undo() && approx(apvts.getRawParameterValue("gain")->load(), gainBefore) &&
              approx(apvts.getRawParameterValue("cutoff")->load(), 7000.0) &&
              approx(apvts.getRawParameterValue("res")->load(), 0.375) && host.count("B4") == 0,
          "undoing a drag during automation of another control: the drag only");
    check(apvts.redo() && approx(apvts.getRawParameterValue("gain")->load(), gainAfter) &&
              approx(apvts.getRawParameterValue("res")->load(), 0.375) && host.count("B5") == 0,
          "and redo puts the drag back, the drag only");
    apvts.redo();
  }
  apvts.disconnectFromHost();

  // Listeners that edit: resonance that follows the cutoff, a mode that
  // starts at -12 dB. What they do in answer to an edit is part of its step,
  // and an undo or redo records nothing. Before, the listener's edit during
  // an undo was pushed as a step of its own, which threw away the redo just
  // made -- with one such listener nothing could ever be redone; its edit
  // inside a plain edit was a second step; and the mode's reset, answering a
  // half-restored state, undid a mode switch to -12 dB rather than the
  // user's gain.
  {
    UndoHistory linkedHistory;
    AudioProcessorValueTreeState linked(&linkedHistory, "PARAMETERS", makeLayout());
    FakeHost linkedHost;
    linked.connectToHost(linkedHost.link());
    struct Rules : AudioProcessorValueTreeState::Listener {
      AudioProcessorValueTreeState* s = nullptr;
      bool undoRefused = false;
      void parameterChanged(const std::string& id, float v) override {
        if (id == "cutoff") s->setParameterValue(kRes, v / 20000.0f);
        if (id == "mode") s->setParameterValue(kGain, -12.0f);
        if (id == "voices") undoRefused = !s->undo();
      }
    } rules;
    rules.s = &linked;
    for (const char* id : {"cutoff", "mode", "voices"}) linked.addParameterListener(id, &rules);
    auto value = [&linked](const char* id) { return (double) linked.getRawParameterValue(id)->load(); };

    linked.beginGesture(kCutoff);
    linked.setParameterValue(kCutoff, 8000.0f);
    linked.endGesture(kCutoff);
    check(linkedHistory.size() == 1 && approx(value("res"), 0.4), "a drag the resonance follows is one step");
    check(linked.undo() && approx(value("cutoff"), 1000.0) && approx(value("res"), 0.25) &&
              linkedHistory.size() == 1 && linked.canRedo(),
          "undoing it restores both, records nothing, and can be redone");
    check(linked.redo() && approx(value("cutoff"), 8000.0) && approx(value("res"), 0.4),
          "redo puts both back");

    linked.setParameterValue(kCutoff, 2000.0f);
    check(linkedHistory.size() == 2 && approx(value("res"), 0.1),
          "an edit outside a gesture, and the listener's edit inside it, are one step");
    check(linked.undo() && approx(value("cutoff"), 8000.0) && approx(value("res"), 0.4) && linked.canRedo(),
          "which one undo takes back");
    linked.redo();

    linked.setParameterValue(kGain, -6.0f);
    linked.beginGesture(kMode);
    linked.setParameterValue(kMode, 2.0f);
    linked.endGesture(kMode);
    check(approx(value("gain"), -12.0) && linkedHistory.undoLabel() == "Mode",
          "choosing a mode resets the gain, in the mode's step");
    linkedHost.log.clear();
    check(linked.undo() && value("mode") == 1.0 && approx(value("gain"), -6.0) &&
              approx(linkedHost.values[kGain], -6.0) && linkedHost.count("S0=-12") == 0,
          "undoing the mode brings back the user's gain, not the reset one, and the host is never sent "
          "the reset");
    check(linked.redo() && value("mode") == 2.0 && approx(value("gain"), -12.0), "and redo the reset");

    const size_t steps = linkedHistory.size();
    linked.setParameterValue(kVoices, 3.0f);
    check(rules.undoRefused && value("voices") == 3.0 && linkedHistory.size() == steps + 1 &&
              value("mode") == 2.0,
          "an undo asked for by a listener while an edit is under way is refused");
  }

  // The non-parameter state written directly -- the tab the user moved to,
  // a sample the plugin loaded -- is not undoable, and undoing a knob turned
  // before it must not undo it either. Every parameter step put the whole
  // state back as it was before the knob: the tab jumped back, and the bag
  // named the old sample while the DSP played the new one.
  {
    UndoHistory stateHistory;
    AudioProcessorValueTreeState st(&stateHistory, "PARAMETERS", makeLayout());
    st.state.setString("sample", "kick.wav");
    st.setParameterValue(kGain, -6.0f);
    st.state.setString("tab", "filter");
    st.state.setString("sample", "snare.wav");
    check(st.undo() && st.getRawParameterValue("gain")->load() == 0.0f &&
              st.state.getString("tab") == "filter" && st.state.getString("sample") == "snare.wav",
          "undoing a knob leaves the state written since: the tab, the sample loaded");
    check(st.redo() && approx(st.getRawParameterValue("gain")->load(), -6.0) &&
              st.state.getString("sample") == "snare.wav",
          "and so does redo");
    st.editState("load sample", [](StateBag& s) { s.setString("sample", "hat.wav"); });
    check(st.undo() && st.state.getString("sample") == "snare.wav" && st.state.getString("tab") == "filter",
          "a step that edited the state undoes it");
    check(st.redo() && st.state.getString("sample") == "hat.wav", "and redoes it");
  }

  // A DSP whose loadState is replaceState -- a processor ported from the
  // reference -- under the preset bar, which loads a preset through
  // editWholeState and the plugin's own restore path. replaceState started
  // the history again every time: the preset load threw away every step
  // before it, and undoing it emptied the history mid-undo, so it could not
  // be redone and nothing before it could be undone.
  {
    UndoHistory presetHistory;
    AudioProcessorValueTreeState ported(&presetHistory, "PARAMETERS", makeLayout());
    FakeHost presetHost;
    AudioProcessorValueTreeState::HostLink link = presetHost.link();
    link.saveState = [&ported](std::vector<uint8_t>& out) {
      out.clear();
      ported.copyState().serialise(out);
      return true;
    };
    link.loadState = [&ported, &presetHost](const std::vector<uint8_t>& bytes, std::string*) {
      StateBag bag;
      if (!bag.deserialise(bytes.data(), bytes.size())) return false;
      ported.replaceState(bag); // the DSP's loadState
      for (int i = 0; i < kCount; ++i) presetHost.values[i] = ported.parameterAt(i)->rawValue().load();
      return true;
    };
    ported.connectToHost(link);
    for (int i = 0; i < kCount; ++i) presetHost.values[i] = ported.parameterAt(i)->rawValue().load();

    ported.setParameterValue(kGain, -6.0f);
    StateBag crunch;
    crunch.setDouble("param.gain", -20.0);
    crunch.setDouble("param.mode", 2.0);
    std::vector<uint8_t> crunchBytes;
    crunch.serialise(crunchBytes);
    check(ported.editWholeState("Crunch", [&](std::string* why) { return link.loadState(crunchBytes, why); }) &&
              approx(ported.getRawParameterValue("gain")->load(), -20.0) && presetHistory.size() == 2,
          "a preset loaded through replaceState is a step after the edits before it, not instead of them");
    check(ported.undo() && approx(ported.getRawParameterValue("gain")->load(), -6.0) &&
              ported.getRawParameterValue("mode")->load() == 1.0f && ported.canRedo() && ported.canUndo(),
          "undoing it brings back the state before it, and leaves redo and the earlier steps");
    check(ported.undo() && ported.getRawParameterValue("gain")->load() == 0.0f, "the edit before it undoes");
    check(ported.redo() && ported.redo() && approx(ported.getRawParameterValue("gain")->load(), -20.0) &&
              ported.getRawParameterValue("mode")->load() == 2.0f,
          "and both redo, the preset whole");
    StateBag session;
    session.setDouble("param.gain", -3.0);
    ported.replaceState(session);
    check(!ported.canUndo() && !ported.canRedo(), "a session the host loads still starts the history again");
  }

  // ── State round trip ──
  std::printf("\n-- state --\n");
  apvts.state.setString("sample", "snare.wav");
  StateBag saved = apvts.copyState();
  std::vector<uint8_t> bytes;
  saved.serialise(bytes);
  {
    AudioProcessorValueTreeState fresh(nullptr, "PARAMETERS", makeLayout());
    StateBag loaded;
    check(loaded.deserialise(bytes.data(), bytes.size()), "the saved state is a StateBag that reads back");
    fresh.replaceState(loaded);
    bool all = true;
    for (int i = 0; i < kCount; ++i)
      all = all && fresh.parameterAt(i)->rawValue().load() == apvts.parameterAt(i)->rawValue().load();
    check(all, "every parameter restored exactly");
    check(fresh.state.getString("sample") == "snare.wav" && fresh.state.size() == 1,
          "and the non-parameter state, without the APVTS's own keys");
    check(loaded.getString("@type") == "PARAMETERS", "the state is typed, as the reference's tree is");

    StateBag partial;
    partial.setDouble("param.gain", -30.0);
    partial.setString("param.voices", "nan");
    fresh.replaceState(partial);
    check(approx(fresh.getRawParameterValue("gain")->load(), -30.0) &&
              fresh.getRawParameterValue("voices")->load() == 8.0f &&
              fresh.getRawParameterValue("mode")->load() == 1.0f && fresh.state.empty(),
          "a bag missing a parameter, or naming it NaN, restores the default");
  }

  // The same, through a DSP shaped as the wrappers expect, driven as they do.
  {
    PortedDsp a;
    std::vector<float> l(64, 1.0f), r(64, 1.0f);
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 64);
    const float p[kCount] = {-6.0f, 8.0f, 0.0f, 1.0f, 1000.0f, 0.25f};
    a.process(io, p);
    check(approx(l[10], std::pow(10.0, -6.0 / 20.0), 1e-5),
          "a ported DSP reads p[] through getRawParameterValue and processes with it");
    a.apvts.state.setString("ir", "hall.wav");
    StateBag bag;
    a.saveState(bag);
    std::vector<uint8_t> blob;
    bag.serialise(blob);
    PortedDsp b;
    StateBag back;
    back.deserialise(blob.data(), blob.size());
    b.loadState(back);
    check(approx(b.gain->load(), -6.0) && b.apvts.state.getString("ir") == "hall.wav",
          "its saveState/loadState carry the APVTS through a session");
  }
}

/** A sequencer's steps, a drawn curve: more values than any knob panel. */
void testStateBagLarge() {
  std::printf("a bag of very many values\n");
  const int n = 100000;
  const auto keyOf = [](int i) { return "step/" + std::to_string(i); };
  const auto start = std::chrono::steady_clock::now();
  StateBag bag;
  for (int i = 0; i < n; ++i) bag.setInt(keyOf(i).c_str(), i);
  for (int i = 0; i < n; i += 7) bag.setInt(keyOf(i).c_str(), -i); // in place
  std::vector<uint8_t> blob;
  bag.serialise(blob);
  StateBag back;
  check(back.deserialise(blob.data(), blob.size()), "100000 values that were saved are opened again");
  bool same = back.size() == (size_t) n && bag.size() == (size_t) n;
  for (int i = 0; same && i < n; ++i)
    same = back.getInt(keyOf(i).c_str(), -1) == (i % 7 ? i : -i) && back.keyAt((size_t) i) == keyOf(i);
  check(same && !back.has("step/100000") && !back.has(""), "...each under its key, in the order first written");
  const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  check(took < 5.0, "...in no time to speak of");

  StateBag copy = back;
  copy.setInt("step/3", 33);
  copy.setInt("another", 1);
  check(copy.getInt("step/3") == 33 && copy.getInt("another") == 1 && back.getInt("step/3") == 3 &&
            !back.has("another"),
        "a copy is a bag of its own");
  StateBag moved = std::move(copy);
  check(moved.getInt("step/99999") == 99999 && moved.getInt("another") == 1, "...and so is one moved to");
  back.clear();
  back.setInt("step/5", 1);
  check(back.size() == 1 && back.getInt("step/5") == 1 && !back.has("step/6"), "a cleared bag has nothing from before");

  // Every size around where the bag starts to keep an index.
  bool every = true;
  for (int count = 0; count < 300; ++count) {
    StateBag b;
    for (int i = 0; i < count; ++i) b.setInt(keyOf(i).c_str(), i);
    for (int i = 0; i < count; ++i) every = every && b.getInt(keyOf(i).c_str(), -1) == i;
    every = every && !b.has(keyOf(count).c_str()) && b.size() == (size_t) count;
  }
  check(every, "a bag of any size from 0 to 299 finds each key, and no other");

  // A blob made by hand may have a key twice: the first counts, few or many.
  bool first = true;
  for (int count : {3, 200}) {
    std::vector<uint8_t> twice;
    const auto u32 = [&](uint32_t v) { for (int k = 0; k < 4; ++k) twice.push_back((uint8_t) (v >> (8 * k))); };
    u32((uint32_t) count);
    for (int i = 0; i < count; ++i) {
      const std::string key = i == count - 1 ? keyOf(0) : keyOf(i);
      const std::string value = std::to_string(i);
      u32((uint32_t) key.size());
      twice.insert(twice.end(), key.begin(), key.end());
      u32((uint32_t) value.size());
      twice.insert(twice.end(), value.begin(), value.end());
    }
    StateBag b;
    first = first && b.deserialise(twice.data(), twice.size()) && b.size() == (size_t) count &&
            b.getInt(keyOf(0).c_str(), -1) == 0;
  }
  check(first, "of two values under one key in a blob, the first is read");

  // Which entries are files.
  StateBag plain, files;
  plain.setString("a", "1");
  plain.setString("path", "/x.wav");
  plain.setString("b", "2");
  files.setString("a", "1");
  files.setFile("path", "/x.wav");
  files.setString("b", "2");
  std::vector<uint8_t> plainBytes, fileBytes, unmarked;
  plain.serialise(plainBytes);
  files.serialise(fileBytes);
  files.serialise(unmarked, false);
  StateBag opened;
  check(opened.deserialise(fileBytes.data(), fileBytes.size()) && opened.size() == 3 && !opened.isFile(0) &&
            opened.isFile(1) && !opened.isFile(2) && opened.getString("path") == "/x.wav" && !opened.has("@files"),
        "a file is still marked as one when the bag is read back");
  check(unmarked == plainBytes && fileBytes.size() > plainBytes.size(),
        "a bag with no file is written as it always was");
  StateBag carried;
  carried.copyEntry("path", opened);
  carried.copyEntry("a", opened);
  carried.copyEntry("none", opened);
  check(carried.size() == 2 && carried.isFile(0) && !carried.isFile(1), "an entry copied takes its mark along");
  opened.setString("path", "words");
  check(!opened.isFile(1), "...and loses it when it is set to something else");
  bool kept4 = true;
  for (const std::vector<uint8_t>& marks : {std::vector<uint8_t>{1, 0, 0}, std::vector<uint8_t>{9, 0, 0, 0},
                                            std::vector<uint8_t>{1, 0, 0, 0, 1, 0, 0, 0}, std::vector<uint8_t>{}}) {
    StateBag own = plain;
    own.setBytes("@files", marks.data(), marks.size());
    std::vector<uint8_t> bytes;
    own.serialise(bytes);
    StateBag read;
    kept4 = kept4 && read.deserialise(bytes.data(), bytes.size()) && read.size() == 4 && !read.isFile(1);
  }
  check(kept4, "marks that make no sense are an entry like any other");

  // A count with nothing behind it is refused before anything is made for it.
  const uint8_t liar[] = {0xff, 0xff, 0xff, 0x7f, 1, 0, 0, 0, 'a', 0, 0, 0, 0};
  StateBag kept;
  kept.setInt("a", 7);
  check(!kept.deserialise(liar, sizeof(liar)) && kept.getInt("a") == 7,
        "a count the bytes cannot hold is refused, and the bag is as it was");
}

/** A compressor's gain reduction, in a processor shaped as a ported one is. */
struct MeteredDsp {
  static AudioProcessorValueTreeState::ParameterLayout layout() {
    auto made = makeLayout();
    made.add(std::make_unique<AudioParameterFloat>(
        "gr", "Reduction", NormalisableRange<float>(0.0f, 24.0f), 0.0f,
        RangedAudioParameter::Attributes().withLabel("dB").withReadOnly(true)));
    return made;
  }
  enum { kReduction = kCount, kAll };
  UndoHistory history;
  AudioProcessorValueTreeState apvts{&history, "PARAMETERS", layout()};
  void process(const float* p, float reduction) {
    apvts.updateFromHost(p, kAll);
    apvts.reportValue(kReduction, reduction);
  }
  float readout(int i) const { return apvts.parameterAt(i)->rawValue().load(); }
};

static void testMeters() {
  std::printf("\n-- a meter, and the edges --\n");
  const float nan = std::numeric_limits<float>::quiet_NaN();
  MeteredDsp dsp;
  AudioProcessorValueTreeState& apvts = dsp.apvts;
  Recorder heard;
  apvts.addParameterListener("gr", &heard);
  // As a wrapper hands them over: the meter's place holds its default.
  float p[MeteredDsp::kAll] = {-6.0f, 8.0f, 0.0f, 1.0f, 1000.0f, 0.25f, 0.0f};
  dsp.process(p, 6.5f);
  check(dsp.readout(MeteredDsp::kReduction) == 6.5f, "the DSP reports its reduction, and readout() has it");
  apvts.dispatchPendingChanges();
  check(heard.heard.size() == 1 && heard.heard[0].second == 6.5f, "a listener hears it on the next tick");
  apvts.updateFromHost(p, MeteredDsp::kAll);
  check(dsp.readout(MeteredDsp::kReduction) == 6.5f, "the host's next block does not write over it");
  apvts.dispatchPendingChanges();
  check(heard.heard.size() == 1, "nor do listeners hear it fall and rise again");
  float hostSays = 2.0f; // what the host was last told: a block or more behind
  AudioProcessorValueTreeState::HostLink link;
  link.getParameter = [&](int i) { return i == MeteredDsp::kReduction ? hostSays : p[i]; };
  link.setParameter = [&](int i, float v) { p[i] = v; };
  apvts.connectToHost(link);
  apvts.syncFromHost();
  check(dsp.readout(MeteredDsp::kReduction) == 6.5f, "nor does a tick put back what the host was last told");
  {
    // An editor with parameters of its own, which nothing reports to.
    AudioProcessorValueTreeState editor(nullptr, "PARAMETERS", MeteredDsp::layout());
    editor.connectToHost(link);
    editor.syncFromHost();
    check(editor.parameterAt(MeteredDsp::kReduction)->rawValue().load() == 2.0f,
          "one that only watches the host shows what the host shows");
  }
  apvts.reportValue(MeteredDsp::kReduction, 99.0f);
  check(dsp.readout(MeteredDsp::kReduction) == 24.0f, "a reading stays in its range");
  apvts.reportValue(MeteredDsp::kReduction, nan);
  apvts.reportValue(kGain, 3.0f);
  apvts.reportValue(-1, 1.0f);
  apvts.reportValue(MeteredDsp::kAll, 1.0f);
  check(dsp.readout(MeteredDsp::kReduction) == 24.0f && dsp.readout(kGain) == -6.0f,
        "a NaN is not one, and a knob is not the DSP's to report");
  apvts.setParameterValue(MeteredDsp::kReduction, 1.0f);
  check(dsp.readout(MeteredDsp::kReduction) == 24.0f, "nobody can turn it");
  StateBag session = apvts.copyState();
  check(!session.has("param.gr") && session.has("param.gain"), "it is not in a session");
  session.setDouble("param.gr", 3.0);
  apvts.replaceState(session);
  check(dsp.readout(MeteredDsp::kReduction) == 24.0f, "and one that says it is does not move it");

  // ── No number at all ──
  apvts.setParameterValue(kGain, -12.0f);
  apvts.setParameterValue(kGain, nan);
  check(dsp.readout(kGain) == -12.0f, "an edit to NaN leaves a knob where it is, not at its minimum");
  StateBag broken = apvts.copyState();
  broken.setString("param.gain", "nan");
  apvts.replaceState(broken);
  check(dsp.readout(kGain) == 0.0f, "a session holding one gives the default, not the minimum");
  {
    AudioParameterFloat typed("t", "Typed", NormalisableRange<float>(0.0f, 10.0f), 4.0f,
                              RangedAudioParameter::Attributes().withValueFromStringFunction(
                                  [nan](const std::string&) { return nan; }));
    check(std::fabs(typed.getValueForText("what?") - 0.4f) < 1e-6f, "nor does text read as one move it");
  }

  // ── Positions ──
  bool counted = true;
  for (int steps = 1; steps <= 2000; ++steps)
    for (float interval : {0.1f, 0.01f, 0.05f, 0.3f, 0.7f}) {
      AudioParameterFloat f("f", "F", NormalisableRange<float>(0.0f, interval * (float) steps, interval), 0.0f);
      counted = counted && f.getNumSteps() == steps + 1;
    }
  check(counted, "every position of an interval is counted, whatever floats make of the division");
  check(AudioParameterFloat("f", "F", NormalisableRange<float>(0.0f, 1.0e9f, 1.0e-6f), 0.0f).getNumSteps() == 0x7fffffff,
        "and more of them than an int holds is as good as continuous");

  // ── A session that arrives in the middle of a drag ──
  {
    UndoHistory history;
    AudioProcessorValueTreeState tree(&history, "PARAMETERS", makeLayout());
    tree.setParameterValue(kGain, -40.0f); // the session before
    AudioProcessorValueTreeState other(nullptr, "PARAMETERS", makeLayout());
    other.setParameterValue(kGain, -10.0f);
    tree.beginGesture(kGain);
    tree.setParameterValue(kGain, -30.0f);
    tree.replaceState(other.copyState());
    tree.setParameterValue(kGain, -5.0f);
    tree.endGesture(kGain);
    tree.undo();
    const float back = tree.getRawParameterValue("gain")->load();
    char line[160];
    std::snprintf(line, sizeof(line), "undoing the drag goes back to the session that arrived (%g dB), not the one before",
                  (double) back);
    check(std::fabs(back + 10.0f) < 1e-4f && !tree.canUndo(), line);
  }
}

// ── Listeners that write, and a state that is loaded ─────────────────────────

/** Three linked parameters: a mode that starts at -6 dB, and a macro the gain
 *  follows. The gain before the mode in the layout, or after it. */
struct LinkedRig : AudioProcessorValueTreeState::Listener {
  using State = AudioProcessorValueTreeState;
  static State::ParameterLayout layout(bool gainFirst) {
    State::ParameterLayout l;
    if (gainFirst) l.add(std::make_unique<AudioParameterFloat>("gain", "Gain", -60.0f, 12.0f, 0.0f));
    l.add(std::make_unique<AudioParameterChoice>("mode", "Mode", std::vector<std::string>{"A", "B", "C"}, 0));
    if (!gainFirst) l.add(std::make_unique<AudioParameterFloat>("gain", "Gain", -60.0f, 12.0f, 0.0f));
    l.add(std::make_unique<AudioParameterFloat>("macro", "Macro", 0.0f, 1.0f, 0.0f));
    return l;
  }
  explicit LinkedRig(bool gainFirst) : state(&history, "S", layout(gainFirst)) {
    gain = state.indexOf("gain");
    mode = state.indexOf("mode");
    macro = state.indexOf("macro");
    for (const char* id : {"gain", "mode", "macro"}) state.addParameterListener(id, this);
    link.getParameter = [this](int i) { return host[i]; };
    link.setParameter = [this](int i, float v) { host[i] = v; };
    link.saveState = [this](std::vector<uint8_t>& out) {
      out.assign((const uint8_t*) host, (const uint8_t*) host + sizeof(host));
      return true;
    };
    // As a wrapper restores one: the parameters, and the DSP is not asked.
    link.loadState = [this](const std::vector<uint8_t>& bytes, std::string*) {
      std::memcpy(host, bytes.data(), sizeof(host));
      return true;
    };
  }
  void parameterChanged(const std::string& id, float v) override {
    told.push_back({id, v});
    if (id == "mode") state.setParameterValue(gain, -6.0f);
    if (id == "macro") state.setParameterValue(gain, v * 12.0f);
    if (then) then(id);
  }
  float at(int i) const { return state.parameterAt(i)->rawValue().load(); }
  /** What a session or a preset holds. */
  std::vector<uint8_t> saved(float gainDb, float modeAt) const {
    float v[3] = {};
    v[gain] = gainDb;
    v[mode] = modeAt;
    return std::vector<uint8_t>((const uint8_t*) v, (const uint8_t*) v + sizeof(v));
  }
  bool holds(float gainDb, float modeAt) const {
    return at(gain) == gainDb && host[gain] == gainDb && at(mode) == modeAt && host[mode] == modeAt;
  }

  UndoHistory history;
  State state;
  State::HostLink link;
  float host[3] = {};
  int gain = 0, mode = 0, macro = 0;
  std::vector<std::pair<std::string, float>> told;
  std::function<void(const std::string&)> then;
};

static void testLoadedStateWins() {
  std::printf("\n-- a loaded state, and listeners that write --\n");
  using Told = std::vector<std::pair<std::string, float>>;
  for (const bool gainFirst : {true, false}) {
    char line[200];
    const auto say = [&line, gainFirst](const char* what) {
      std::snprintf(line, sizeof(line), "%s (the gain %s the mode)", what, gainFirst ? "before" : "after");
      return line;
    };
    const Told both = gainFirst ? Told{{"gain", -20.0f}, {"mode", 2.0f}} : Told{{"mode", 2.0f}, {"gain", -20.0f}};
    StateBag session;
    session.setDouble("param.gain", -20.0);
    session.setDouble("param.mode", 2.0);
    {
      LinkedRig r(gainFirst);
      r.state.connectToHost(r.link);
      r.state.syncFromHost();
      r.link.loadState(r.saved(-20.0f, 2.0f), nullptr); // the wrapper first, then the DSP's loadState
      r.state.replaceState(session);
      const bool whole = r.holds(-20.0f, 2.0f) && r.told == both;
      r.state.syncFromHost();
      r.state.syncFromHost();
      check(whole && r.holds(-20.0f, 2.0f) && r.told == both,
            say("replaceState: the saved gain, not the mode's reset, here and at the host, each told once"));
      r.host[r.mode] = 1.0f;
      r.state.syncFromHost();
      check(r.holds(-6.0f, 1.0f), "and once it is in, a mode the host automates resets the gain again");
    }
    {
      LinkedRig r(gainFirst); // no editor open
      r.state.replaceState(session);
      check(r.at(r.gain) == -20.0f && r.at(r.mode) == 2.0f && r.told == both, say("the same with nothing connected"));
    }
    {
      LinkedRig r(gainFirst);
      r.state.connectToHost(r.link);
      r.state.syncFromHost();
      r.link.loadState(r.saved(-20.0f, 2.0f), nullptr);
      r.state.syncFromHost();
      check(r.holds(-20.0f, 2.0f) && r.told == both && r.history.size() == 0, say("a session heard of on the tick"));
    }
    {
      LinkedRig r(gainFirst);
      r.state.connectToHost(r.link);
      r.state.syncFromHost();
      r.link.loadState(r.saved(-20.0f, 2.0f), nullptr);
      r.state.updateFromHost(r.host, 3);
      r.state.dispatchPendingChanges();
      check(r.holds(-20.0f, 2.0f) && r.told == both, say("and by way of the audio thread"));
    }
    {
      // By the tick alone, where the saved gain is the one there is already:
      // the link says that a whole state was loaded.
      LinkedRig r(gainFirst);
      uint32_t loads = 7;
      r.link.stateLoads = [&loads] { return loads; };
      r.state.connectToHost(r.link);
      r.state.syncFromHost();
      r.link.loadState(r.saved(0.0f, 2.0f), nullptr);
      ++loads;
      r.state.syncFromHost();
      r.state.syncFromHost();
      check(r.holds(0.0f, 2.0f) && r.told == Told{{"mode", 2.0f}} && r.history.size() == 0,
            say("a session whose gain is the present one keeps it, heard of on the tick"));
      r.host[r.mode] = 1.0f;
      r.state.syncFromHost();
      check(r.holds(-6.0f, 1.0f), "and a mode automated after it resets the gain as ever");
    }
    for (const float level : {-20.0f, 0.0f}) { // 0: where the gain already is
      LinkedRig r(gainFirst);
      r.link.loadState(r.saved(level, 2.0f), nullptr);
      r.state.updateFromHost(r.host, 3);
      r.state.connectToHost(r.link);
      r.state.syncFromHost();
      check(r.holds(level, 2.0f), say(level != 0.0f ? "an editor opened after the session does not change the sound"
                                                   : "nor when the saved gain is the default"));
    }
    for (const float level : {-20.0f, 0.0f}) {
      LinkedRig r(gainFirst);
      r.state.connectToHost(r.link);
      r.state.syncFromHost();
      const bool done = r.state.editWholeState(
          "Preset", [&](std::string* why) { return r.link.loadState(r.saved(level, 2.0f), why); });
      check(done && r.holds(level, 2.0f) && r.history.size() == 1 && r.state.undo() && r.holds(0.0f, 0.0f) &&
                r.state.redo() && r.holds(level, 2.0f),
            say(level != 0.0f ? "a preset keeps its own gain, undone and redone too" : "and one whose gain is the present one"));
    }
  }

  // A listener that loads another state, or asks for an undo, from its call.
  {
    LinkedRig r(false);
    StateBag first, second;
    first.setDouble("param.mode", 2.0);
    first.setDouble("param.gain", -20.0);
    first.setString("sample", "first");
    second.setDouble("param.mode", 1.0);
    second.setDouble("param.gain", -30.0);
    second.setDouble("param.macro", 0.5);
    second.setString("sample", "second");
    r.state.setParameterValue(r.gain, -1.0f);
    r.told.clear();
    bool refused = false, loaded = false;
    r.then = [&](const std::string&) {
      if (loaded) return;
      loaded = true;
      refused = !r.state.undo();
      r.state.replaceState(second);
    };
    r.state.replaceState(first);
    check(refused && r.at(r.mode) == 1.0f && r.at(r.gain) == -30.0f && r.at(r.macro) == 0.5f &&
              r.state.state.getString("sample") == "second" && !r.state.canUndo(),
          "a state loaded by a listener told of another is whole, and no undo runs in between");
    check(r.told == Told{{"mode", 2.0f}, {"mode", 1.0f}, {"gain", -30.0f}, {"macro", 0.5f}},
          "and nobody is told afterwards of what it replaced");
  }

  // One that loads the file `state` names, as a sampler's does: what it reads
  // is the state being loaded, and not the one before it.
  {
    LinkedRig r(false);
    r.link.saveState = [](std::vector<uint8_t>& out) {
      out.assign(1, 0);
      return true;
    };
    r.link.loadState = [&r](const std::vector<uint8_t>&, std::string*) { // which never calls replaceState
      r.host[r.mode] = 1.0f;
      return true;
    };
    std::string read;
    r.then = [&](const std::string& id) {
      if (id != "mode") return;
      read = r.state.state.getString("sample");
      r.state.state.setString("read", read);
    };
    r.state.state.setString("sample", "old.wav");
    StateBag session;
    session.setDouble("param.mode", 1.0);
    session.setString("sample", "kick.wav");
    r.state.replaceState(session);
    check(read == "kick.wav" && r.state.state.getString("read") == "kick.wav",
          "a listener told of a session's parameter reads that session's state, and keeps what it writes there");
    r.state.editState("Preset", [&](StateBag& s) {
      s.setString("sample", "snare.wav");
      r.state.setParameterValue(r.mode, 2.0f);
    });
    read.clear();
    const bool undone = r.state.undo() && read == "kick.wav";
    check(undone && r.state.redo() && read == "snare.wav", "...an undone or redone edit's too");
    r.state.connectToHost(r.link);
    r.host[r.mode] = 1.0f;
    r.state.syncFromHost();
    r.state.state.setString("sample", "kick.wav");
    const bool loaded = r.state.editWholeState("Whole", [&](std::string*) {
      r.host[r.mode] = 2.0f;
      r.state.state.setString("sample", "snare.wav");
      return true;
    });
    read.clear();
    check(loaded && r.state.undo() && read == "kick.wav", "...and that of a whole state undone");
  }

  // The user drags a control while the host moves another, whose listener
  // closes the page the drag is on: the drag ends there, and is a step.
  for (const bool preset : {false, true}) {
    LinkedRig r(false);
    r.state.connectToHost(r.link);
    r.state.syncFromHost();
    r.state.beginGesture(r.macro);
    r.state.setParameterValue(r.macro, 0.5f);
    r.then = [&](const std::string& id) {
      if (id == "mode") r.state.endGesture(r.macro);
    };
    if (preset) {
      r.state.editWholeState("Preset", [&](std::string*) {
        r.host[r.mode] = 1.0f;
        return true;
      });
    } else {
      r.host[r.mode] = 1.0f;
      r.state.syncFromHost();
    }
    check(r.at(r.macro) == 0.5f && r.history.size() == 1 && r.state.undo() && r.at(r.macro) == 0.0f,
          preset ? "...or by a preset loaded meanwhile" : "a drag ended by a listener told of the host's change undoes");
  }

  // Four in a ring, each written to by the one before.
  {
    using State = AudioProcessorValueTreeState;
    State::ParameterLayout l;
    for (const char* id : {"a", "b", "c", "d"}) l.add(std::make_unique<AudioParameterFloat>(id, id, 0.0f, 100.0f, 0.0f));
    State ring(nullptr, "R", std::move(l));
    struct Next : State::Listener {
      State* s = nullptr;
      void parameterChanged(const std::string& id, float v) override {
        const int i = s->indexOf(id);
        s->setParameterValue((i + 1) % 4, i == 3 ? v : v + 1.0f);
      }
    } next;
    next.s = &ring;
    for (const char* id : {"a", "b", "c", "d"}) ring.addParameterListener(id, &next);
    float host[4] = {};
    State::HostLink link;
    link.getParameter = [&](int i) { return host[i]; };
    link.setParameter = [&](int i, float v) { host[i] = v; };
    const auto are = [&](float a, float b, float c, float d) {
      const float want[4] = {a, b, c, d};
      bool ok = true;
      for (int i = 0; i < 4; ++i) ok = ok && ring.parameterAt(i)->rawValue().load() == want[i] && host[i] == want[i];
      return ok;
    };
    ring.connectToHost(link);
    ring.syncFromHost();
    const float saved[4] = {40.0f, 7.0f, 60.0f, 3.0f};
    std::memcpy(host, saved, sizeof(host));
    ring.syncFromHost();
    const bool loaded = are(40.0f, 7.0f, 60.0f, 3.0f);
    host[1] = 20.0f; // automation of one: the others follow it, and it stays where the host has it
    ring.syncFromHost();
    check(loaded && are(22.0f, 20.0f, 21.0f, 22.0f), "parameters linked in a ring come back as saved, and follow the one automated");
  }

  // Automation of a linked parameter is not the user's edit.
  {
    LinkedRig r(false);
    r.state.connectToHost(r.link);
    r.state.syncFromHost();
    r.state.setParameterValue(r.mode, 2.0f);
    r.state.setParameterValue(r.mode, 1.0f);
    r.state.undo();
    r.host[r.macro] = 0.01f;
    r.state.syncFromHost();
    const bool redoKept = r.state.canRedo();
    for (int t = 2; t <= 100; ++t) {
      r.host[r.macro] = (float) t / 100.0f;
      if (t % 2) r.state.updateFromHost(r.host, 3);
      if (t % 2) r.state.dispatchPendingChanges();
      else r.state.syncFromHost();
    }
    check(redoKept && r.history.size() == 2 && r.state.canRedo() && r.history.undoLabel() == "Mode" &&
              r.at(r.gain) == 12.0f && r.host[r.gain] == 12.0f,
          "100 ticks of automation move the linked gain and leave undo and redo as they were");
    check(r.state.undo() && r.at(r.mode) == 0.0f, "and undo takes back the user's edit");
    r.state.beginGesture(r.mode);
    r.host[r.macro] = 0.5f;
    r.state.syncFromHost();
    r.state.endGesture(r.mode);
    check(r.at(r.gain) == 6.0f && !r.state.canUndo(), "nor is it a step for being heard while a control is held");
  }

  // The same listener by way of the controls: what it sets is refused, and a
  // control left where it was put showed a value nobody hears.
  {
    using State = AudioProcessorValueTreeState;
    State::ParameterLayout l;
    l.add(std::make_unique<AudioParameterChoice>("mode", "Mode", std::vector<std::string>{"A", "B", "C"}, 0));
    l.add(std::make_unique<AudioParameterFloat>("gain", "Gain", -60.0f, 12.0f, 0.0f));
    l.add(std::make_unique<AudioParameterBool>("mute", "Mute", false));
    l.add(std::make_unique<AudioParameterChoice>("shape", "Shape", std::vector<std::string>{"X", "Y", "Z"}, 0));
    State s(nullptr, "S", std::move(l));
    gfx::Slider slider;
    gfx::Button button;
    gfx::ComboBox combo;
    State::SliderAttachment sa(s, "gain", slider);
    State::ButtonAttachment ba(s, "mute", button);
    State::ComboBoxAttachment ca(s, "shape", combo);
    struct Sets : State::Listener {
      std::function<void()> set;
      void parameterChanged(const std::string&, float) override { set(); }
    } sets;
    sets.set = [&] {
      slider.setValue(0.25f);
      button.setToggled(true);
      combo.setSelectedIndex(2);
    };
    s.addParameterListener("mode", &sets);
    StateBag session;
    session.setDouble("param.mode", 2.0);
    s.replaceState(session);
    check(s.parameterAt(2)->rawValue().load() == 0.0f && s.parameterAt(3)->rawValue().load() == 0.0f &&
              approx(slider.value(), s.parameterAt(1)->getDefaultValue(), 1e-5) && !button.isToggled() &&
              button.label() == "Off" && combo.selectedIndex() == 0,
          "a slider, a button and a list a listener sets meanwhile go back to what was loaded");
    s.setParameterValue(0, 1.0f);
    check(s.parameterAt(2)->rawValue().load() == 1.0f && s.parameterAt(3)->rawValue().load() == 2.0f &&
              button.isToggled() && combo.selectedIndex() == 2,
          "and set their parameters when the user changes the mode");
  }
}

// ── What the host knows of a control in a plugin's own editor ───────────────
//
// The generated editor asked for the host's menu itself, and a plugin's own
// knobs, bound by the attachments, had none: no MIDI learn, no automation. Nor
// did a mark reach them, and nothing could say which parameter a control shows.

static void testHostsControls() {
  std::printf("\n-- the host's menu and marks, in a plugin's own editor --\n");
  float values[kCount] = {0.0f, 8.0f, 0.0f, 1.0f, 1000.0f, 0.5f};
  std::string asked;
  ParamIndication marks[kCount];
  gfx::EditorHost host;
  host.getParameter = [&](int i) { return values[i]; };
  host.setParameter = [&](int i, float v) { values[i] = v; };
  host.showContextMenu = [&](int i, int x, int y) {
    asked += std::to_string(i) + "@" + std::to_string(x) + "," + std::to_string(y) + " ";
  };
  host.indication = [&](int i) { return i >= 0 && i < kCount ? &marks[i] : nullptr; };

  AudioProcessorValueTreeState state(nullptr, "PARAMETERS", makeLayout());
  state.connectToHost(gfx::hostLinkFrom(host));
  state.syncFromHost();
  gfx::Component editor;
  gfx::Slider slider(gfx::Slider::Style::LinearHorizontal);
  gfx::Button button("x");
  gfx::ComboBox combo;
  gfx::Label inside; // which the mouse meets first
  editor.setBounds({0, 0, 300, 100});
  slider.setBounds({0, 0, 100, 40});
  button.setBounds({100, 0, 100, 40});
  combo.setBounds({200, 0, 100, 40});
  inside.setBounds({10, 10, 20, 20});
  inside.setInterceptsMouse(true);
  editor.addChild(&slider);
  editor.addChild(&button);
  editor.addChild(&combo);
  slider.addChild(&inside);
  gfx::MouseRouter router(editor);
  const auto rightClick = [&](float x) {
    router.mouseDown({x, 30.0f}, 1, false, false, false, /*rightButton=*/true);
    router.mouseUp({x, 30.0f});
  };
  {
    AudioProcessorValueTreeState::SliderAttachment sa(state, "gain", slider);
    AudioProcessorValueTreeState::ButtonAttachment ba(state, "bypass", button);
    AudioProcessorValueTreeState::ComboBoxAttachment ca(state, "mode", combo);
    for (const float x : {50.0f, 150.0f, 250.0f}) rightClick(x);
    check(asked == "0@50,30 2@150,30 3@250,30 ",
          "a right click on each asks the host for that parameter's menu, where it was");
    check(editor.parameterIndexAt({50, 30}) == kGain && editor.parameterIndexAt({150, 30}) == kBypass &&
              editor.parameterIndexAt({250, 30}) == kMode && editor.parameterIndexAt({15, 15}) == kGain &&
              editor.parameterIndexAt({50, 80}) == -1 && editor.parameterIndexAt({-1, 0}) == -1,
          "and each says which parameter it shows, whatever is drawn on it");

    check(slider.mark().a == 0 && combo.mark().a == 0, "nothing is marked to begin with");
    marks[kGain].mapped = true;
    marks[kGain].mappingColour = 0xFF112233u;
    marks[kMode].automation = ParamIndication::Automation::Recording;
    state.syncFromHost();
    check(slider.mark() == gfx::Colour::fromARGB(0xFF112233u) && combo.mark().a != 0 && button.mark().a == 0,
          "the host's marks show on the next tick, on their own controls");
    marks[kMode] = ParamIndication();
    state.syncFromHost();
    check(combo.mark().a == 0 && slider.mark().a != 0, "and go when it takes them back");

    asked.clear();
    slider.onContextMenu = [&](const gfx::MouseEvent&) { asked += "own "; };
    rightClick(50);
    check(asked == "own ", "a menu of the plugin's own comes before the host's");
    slider.onContextMenu = nullptr;
  }
  asked.clear();
  rightClick(50);
  check(asked.empty() && slider.mark().a == 0 && editor.parameterIndexAt({50, 30}) == -1,
        "a control whose attachment is gone says nothing of a parameter");
  editor.removeChild(&slider);
  editor.removeChild(&button);
  editor.removeChild(&combo);
  slider.removeChild(&inside);
}

/** Every parameter's change swaps the panel the controls are in, as a plugin
 *  that shows other controls for another mode does. The attachments were used
 *  after: ASan reads it, and the host's gestures show it. */
static void testPanelSwappedByItsControl() {
  std::printf("\n-- a panel swapped by one of its own controls --\n");
  using State = AudioProcessorValueTreeState;
  struct Panel : gfx::Widget {
    gfx::Button bypass{"Bypass"};
    gfx::ComboBox mode;
    gfx::Slider gain{gfx::Slider::Style::LinearHorizontal};
    State::ButtonAttachment b;
    State::ComboBoxAttachment m;
    State::SliderAttachment g;
    explicit Panel(State& s) : b(s, "bypass", bypass), m(s, "mode", mode), g(s, "gain", gain) {
      addChild(&bypass);
      addChild(&mode);
      addChild(&gain);
      bypass.setBounds({0, 0, 80, 24});
      mode.setBounds({0, 30, 80, 24});
      gain.setBounds({0, 60, 200, 24});
    }
  };
  struct Editor : gfx::Widget, State::Listener {
    State& state;
    std::unique_ptr<Panel> panel;
    int swaps = 0;
    explicit Editor(State& s) : state(s) {
      setBounds({0, 0, 300, 200});
      build();
      for (const char* id : {"bypass", "mode", "gain"}) state.addParameterListener(id, this);
    }
    ~Editor() override {
      for (const char* id : {"bypass", "mode", "gain"}) state.removeParameterListener(id, this);
    }
    void build() {
      panel = std::make_unique<Panel>(state);
      addChild(panel.get());
      panel->setBounds(localBounds());
    }
    void parameterChanged(const std::string&, float) override {
      ++swaps;
      panel.reset();
      build();
    }
  };
  UndoHistory undo;
  State state(&undo, "PARAMETERS", makeLayout());
  FakeHost host;
  state.connectToHost(host.link());
  for (int i = 0; i < kCount; ++i) host.values[i] = state.parameterAt(i)->rawValue().load();
  Editor editor(state);
  gfx::MouseRouter router(editor);
  const auto key = [&](gfx::Component& c, int code) {
    router.setFocus(&c);
    gfx::KeyPress k;
    k.keyCode = code;
    router.keyPressed(k);
  };
  const auto heard = [&] {
    std::string all;
    for (const auto& e : host.log) all += e + " ";
    host.log.clear();
    return all;
  };
  router.mouseDown({10, 10});
  router.mouseUp({10, 10});
  check(editor.swaps == 1 && heard() == "B2 S2=1 E2 " && editor.panel->bypass.isToggled(),
        "a switch clicked: one whole edit, and the new panel shows it");
  key(editor.panel->mode, gfx::KeyPress::Down);
  check(editor.swaps == 2 && heard() == "B3 S3=2 E3 " && editor.panel->mode.selectedIndex() == 2, "a choice stepped");
  key(editor.panel->gain, gfx::KeyPress::Down);
  const std::string stepped = heard();
  check(editor.swaps == 3 && stepped.compare(0, 3, "B0 ") == 0 && stepped.compare(stepped.size() - 3, 3, "E0 ") == 0,
        ("a slider stepped with a key: " + stepped).c_str());
  check(editor.panel->g.binding()->setFromText("-12") && editor.swaps == 4 && heard() == "B0 S0=-12 E0 " &&
            approx(editor.panel->gain.value(), toNormalisedValue(state.parameterAt(kGain)->info(), -12.0f)),
        "a value typed");
  router.mouseDown({100, 70});
  router.mouseMove({140, 70});
  router.mouseMove({180, 70});
  router.mouseUp({180, 70});
  const std::string dragged = heard();
  int open = 0;
  for (const char c : dragged) open += c == 'B' ? 1 : c == 'E' ? -1 : 0;
  check(open == 0, ("a slider dragged: every edit begun is ended, " + dragged).c_str());
  state.setParameterValue(kRes, 0.5f);
  state.setParameterValue(kVoices, 4.0f);
  check(state.undo() && state.getRawParameterValue("voices")->load() == 8.0f &&
            state.getRawParameterValue("res")->load() == 0.5f,
        "and the edits after are undo steps of their own");
}

/** What a control showed for one parameter, given another or left alone. */
static void testControlGivenAnother() {
  std::printf("\n-- a control given another parameter --\n");
  static const char* const kPlaces[] = {"Pre", "Post"};
  static const ParamInfo kParams[] = {
      {"gain", "Gain", "dB", -60.0f, 12.0f, 0.0f, 0},
      {"mix", "Mix", "%", 0.0f, 100.0f, 50.0f, 0},
      {"route", "Route", "", 0.0f, 1.0f, 0.0f, 2, nullptr, kPlaces, 2},
      {"mute", "Mute", "", 0.0f, 1.0f, 0.0f, 2},
  };
  float values[4] = {-60.0f, 90.0f, 1.0f, 0.0f};
  int open[4] = {}, outside = 0;
  gfx::EditorHost host;
  host.getParameter = [&](int i) { return values[i]; };
  host.setParameter = [&](int i, float v) {
    values[i] = v;
    outside += open[i] == 1 ? 0 : 1;
  };
  host.beginGesture = [&](int i) { ++open[i]; };
  host.endGesture = [&](int i) { --open[i]; };
  for (const bool newFirst : {false, true}) {
    values[0] = -60.0f;
    values[1] = 90.0f;
    outside = 0;
    gfx::Widget root;
    root.setBounds({0, 0, 300, 300});
    gfx::Slider knob(gfx::Slider::Style::Rotary);
    root.addChild(&knob);
    knob.setBounds({0, 0, 60, 60});
    gfx::MouseRouter router(root);
    auto bound = std::make_unique<gfx::SliderAttachment>(knob, kParams[0], 0, host);
    router.mouseDown({30, 30});
    router.mouseMove({30, 28});
    if (!newFirst) bound.reset();
    bound = std::make_unique<gfx::SliderAttachment>(knob, kParams[1], 1, host);
    router.mouseMove({30, 27});
    router.mouseUp({30, 27});
    check(values[1] == 90.0f && outside == 0 && open[0] == 0 && open[1] == 0,
          newFirst ? "and when the new attachment is made before the old one goes"
                   : "a drag ends with its parameter, and the next one is left where it is");
    router.mouseDown({30, 30});
    router.mouseMove({30, 20});
    router.mouseUp({30, 20});
    check(values[1] > 90.0f && outside == 0 && open[1] == 0, "the next press drags that one");
  }
  {
    gfx::Slider knob(gfx::Slider::Style::Rotary);
    auto bound = std::make_unique<gfx::SliderAttachment>(knob, kParams[0], 0, host);
    const bool said = knob.accessibleInfo().value.find("dB") != std::string::npos;
    bound.reset();
    knob.setValue(0.25f);
    check(said && knob.accessibleInfo().value == "25%", "the text a reader was given goes with the attachment");
  }

  gfx::Button button("Mute it");
  auto on = std::make_unique<gfx::ButtonAttachment>(button, kParams[2], 2, host);
  check(button.label() == "Post" && button.accessibleInfo().value == "Post", "a switch shows its value's name");
  on = std::make_unique<gfx::ButtonAttachment>(button, kParams[3], 3, host);
  check(button.label() == "Mute it" && button.accessibleInfo().value != "Post",
        ("given one with no names, it has its own label again: " + button.label()).c_str());
  on = std::make_unique<gfx::ButtonAttachment>(button, kParams[2], 2, host);
  on.reset();
  check(button.label() == "Mute it" && button.accessibleInfo().value != "Post", "and with none at all");
  on = std::make_unique<gfx::ButtonAttachment>(button, kParams[2], 2, host);
  button.setLabel("Mine");
  on.reset();
  check(button.label() == "Mine", "a label set meanwhile stays");
}

/** A slider on a parameter that keeps its values to an interval shows the one
 *  it kept, and a key or a notch of the wheel reaches the next. */
static void testIntervalSliders() {
  std::printf("\n-- sliders on a parameter with an interval --\n");
  using State = AudioProcessorValueTreeState;
  char msg[200];
  UndoHistory history;
  State::ParameterLayout layout;
  layout.add(std::make_unique<AudioParameterFloat>("pitch", "Pitch", NormalisableRange<float>(-24.0f, 24.0f, 1.0f), 0.0f,
                                                   RangedAudioParameter::Attributes().withLabel("st")));
  NormalisableRange<float> skewed(20.0f, 20000.0f, 10.0f);
  skewed.setSkewForCentre(1000.0f);
  layout.add(std::make_unique<AudioParameterFloat>("cutoff", "Cutoff", skewed, 20.0f),
             std::make_unique<AudioParameterFloat>("thirds", "Thirds", NormalisableRange<float>(0.0f, 10.0f, 3.0f), 0.0f),
             std::make_unique<AudioParameterFloat>("fours", "Fours", NormalisableRange<float>(0.0f, 10.0f, 4.0f), 0.0f),
             std::make_unique<AudioParameterFloat>("free", "Free", 0.0f, 1.0f, 0.5f));
  State state(&history, "P", std::move(layout));
  const auto value = [&](const char* id) { return state.getRawParameterValue(id)->load(); };

  // Through both attachments: the state's own, which listens, and the SDK's
  // over editorHostFor, which is synced on the tick.
  for (const bool own : {true, false}) {
    gfx::Widget root;
    root.setBounds({0, 0, 100, 100});
    gfx::Slider knob(gfx::Slider::Style::Rotary);
    root.addChild(&knob);
    knob.setBounds({0, 0, 60, 60});
    gfx::MouseRouter router(root);
    router.setFocus(&knob);
    std::unique_ptr<State::SliderAttachment> listening;
    std::unique_ptr<gfx::SliderAttachment> ticked;
    gfx::SliderAttachment* bound = nullptr;
    const auto bind = [&](const char* id) {
      if (own) listening.reset(new State::SliderAttachment(state, id, knob));
      else ticked.reset(new gfx::SliderAttachment(knob, state.getParameter(id)->info(), state.indexOf(id),
                                                  gfx::editorHostFor(state)));
      bound = own ? listening->binding() : ticked.get();
    };
    const auto press = [&](int code) {
      gfx::KeyPress k;
      k.keyCode = code;
      router.keyPressed(k);
      if (!own) bound->sync();
    };
    // What the slider, the readout and a screen reader give for the value.
    const auto shows = [&](const char* id, const char* text) {
      return approx(knob.value(), state.getParameter(id)->getValue()) && bound->displayText() == text &&
             knob.accessibleInfo().value == text;
    };
    const char* name = own ? "the state's attachment" : "the SDK's";

    bind("pitch");
    state.setParameterValue(0, 0.0f);
    bound->sync();
    router.mouseDown({30, 30});
    bool together = true;
    for (int y = 29; y >= 8; --y) {
      router.mouseMove({30, (float) y});
      together = together && approx(knob.value(), state.getParameter("pitch")->getValue());
    }
    router.mouseUp({30, 8});
    std::snprintf(msg, sizeof(msg), "%s: dragged 22 pixels, the parameter is at %g and the readout at %s", name,
                  (double) value("pitch"), bound->displayText().c_str());
    check(together && value("pitch") == 5.0f && shows("pitch", "5.0 st"), msg);
    bound->setFromText("7.3");
    std::snprintf(msg, sizeof(msg), "7.3 typed, the parameter is at %g and the readout at %s", (double) value("pitch"),
                  bound->displayText().c_str());
    check(value("pitch") == 7.0f && shows("pitch", "7.0 st"), msg);
    state.setParameterValue(0, 0.0f);
    bound->sync();
    bool steps = true;
    for (int i = 1; i <= 5; ++i) {
      press(gfx::KeyPress::Up);
      steps = steps && value("pitch") == (float) i;
    }
    for (int i = 4; i >= -5; --i) {
      press(gfx::KeyPress::Down);
      steps = steps && value("pitch") == (float) i;
    }
    check(steps && shows("pitch", "-5.0 st"), "each arrow key is one position, up and down");

    bind("cutoff");
    std::vector<float> went;
    for (int code : {gfx::KeyPress::Up, gfx::KeyPress::Up, gfx::KeyPress::Down, gfx::KeyPress::Down, gfx::KeyPress::Down}) {
      press(code);
      went.push_back(value("cutoff"));
    }
    check(went == std::vector<float>({30.0f, 40.0f, 30.0f, 20.0f, 20.0f}), "on a skewed range too, where it is flattest");

    // 0, 3, 6 and 9 of a range to 10, and 0, 4, 8 and its end.
    for (const char* id : {"thirds", "fours"}) {
      bind(id);
      went.clear();
      for (int i = 0; i < 5; ++i) {
        press(gfx::KeyPress::Up);
        went.push_back(value(id));
      }
      for (int i = 0; i < 4; ++i) {
        press(gfx::KeyPress::Down);
        went.push_back(value(id));
      }
      const bool thirds = id[0] == 't';
      check(went == (thirds ? std::vector<float>({3, 6, 9, 9, 9, 6, 3, 0, 0}) : std::vector<float>({4, 8, 10, 10, 10, 8, 4, 0, 0})) &&
                approx(knob.value(), 0.0),
            thirds ? "an interval that ends short of the range's end stops there"
                   : "one that comes near enough goes to the end, and back");
    }

    bind("free");
    check(!knob.nextStep, "a parameter with no interval has no steps");
    listening.reset();
    ticked.reset();
    knob.nextStep = [](float v, bool up) { return up ? v + 0.25f : v - 0.25f; };
    bind("free");
    press(gfx::KeyPress::Up);
    check(value("free") == 0.75f && (bool) knob.nextStep, "and the plugin's own steps for it are kept");
    state.setParameterValue(4, 0.5f);

    // A listener has the last word.
    struct Below : State::Listener {
      State& state;
      explicit Below(State& s) : state(s) {}
      void parameterChanged(const std::string&, float v) override {
        if (v > 3.0f) state.setParameterValue(0, 3.0f);
      }
    } below(state);
    knob.nextStep = nullptr;
    bind("pitch");
    state.addParameterListener("pitch", &below);
    knob.setValue(1.0f);
    const bool turned = value("pitch") == 3.0f && shows("pitch", "3.0 st");
    bound->setFromText("9");
    check(turned && value("pitch") == 3.0f && shows("pitch", "3.0 st"),
          "a value a listener changed again is shown as it was left");
    state.removeParameterListener("pitch", &below);
  }

  // The generic editor, which is the second of the two in a row of its own.
  state.setParameterValue(0, 0.0f);
  gfx::GenericEditor editor(state.parameterInfos(), 1, gfx::editorHostFor(state), gfx::Font());
  editor.setBounds({0, 0, 360, 60});
  gfx::Slider* row = nullptr;
  for (gfx::Component* child : editor.children())
    if (auto* found = dynamic_cast<gfx::Slider*>(child)) row = found;
  gfx::KeyPress up;
  up.keyCode = gfx::KeyPress::Up;
  for (int i = 0; row && i < 20; ++i) {
    row->keyPressed(up);
    state.syncFromHost();
    editor.sync();
  }
  std::snprintf(msg, sizeof(msg), "20 arrow keys in the generic editor move 20 st: %g", (double) value("pitch"));
  check(row && value("pitch") == 20.0f, msg);
}

// ── PluginHostType ──────────────────────────────────────────────────────────

static void testHostType() {
  std::printf("\n-- PluginHostType --\n");
  char msg[512];
  using H = PluginHostType;
  struct Case {
    const char* path;
    const char* bundle;
    const char* reported;
    H::HostType expect;
    int major;
  };
  const Case cases[] = {
      {"C:\\Program Files\\REAPER (x64)\\reaper.exe", "", "", H::Reaper, 0},
      {"C:\\Program Files\\REAPER (x64)\\reaper_host64.exe", "", "", H::Reaper, 64},
      {"C:\\ProgramData\\Ableton\\Live 11 Suite\\Program\\Ableton Live 11 Suite.exe", "", "", H::AbletonLive, 11},
      {"/Applications/Ableton Live 12 Suite.app/Contents/MacOS/Live", "com.ableton.live", "", H::AbletonLive, 0},
      {"C:\\Program Files\\Bitwig Studio\\5.1\\bin\\BitwigPluginHost-X64-SSE41.exe", "", "", H::BitwigStudio, 64},
      {"/opt/bitwig-studio/bin/BitwigAudioEngine-X64-AVX2", "", "", H::BitwigStudio, 64},
      {"C:\\Program Files\\Steinberg\\Cubase 13\\Cubase13.exe", "", "", H::SteinbergCubase, 13},
      {"C:\\Program Files\\Steinberg\\Nuendo 12\\Nuendo12.exe", "", "", H::SteinbergNuendo, 12},
      {"C:\\Program Files\\Steinberg\\WaveLab 6\\WaveLab6.exe", "", "", H::SteinbergWavelab, 6},
      {"C:\\Program Files\\Steinberg\\VST3PluginTestHost\\VST3PluginTestHost.exe", "", "", H::SteinbergTestHost, 3},
      {"/Applications/Logic Pro X.app/Contents/MacOS/Logic Pro X", "com.apple.logic10", "", H::AppleLogic, 0},
      {"/Applications/GarageBand.app/Contents/MacOS/GarageBand", "com.apple.garageband10", "", H::AppleGarageBand, 0},
      {"/Applications/MainStage 3.app/Contents/MacOS/MainStage 3", "com.apple.mainstage3", "", H::AppleMainStage, 3},
      {"C:\\Program Files\\Avid\\Pro Tools\\ProTools.exe", "", "", H::AvidProTools, 0},
      {"/Applications/Pro Tools.app/Contents/MacOS/Pro Tools", "com.avid.ProTools", "", H::AvidProTools, 0},
      {"C:\\Program Files\\Image-Line\\FL Studio 21\\FL64.exe", "", "", H::FruityLoops, 64},
      {"C:\\Program Files\\Image-Line\\Shared\\ilbridge.exe", "", "", H::FruityLoops, 0},
      {"C:\\Program Files\\PreSonus\\Studio One 6\\Studio One.exe", "", "", H::StudioOne, 0},
      {"/Applications/Studio One 6.app/Contents/MacOS/Studio One 6", "com.presonus.studioone6", "", H::StudioOne, 6},
      {"/usr/bin/ardour8", "", "", H::Ardour, 8},
      {"/opt/Mixbus10/bin/mixbus10", "", "", H::Mixbus, 10},
      {"C:\\Program Files\\Tracktion\\Waveform 13\\Waveform 13.exe", "", "", H::TracktionWaveform, 13},
      {"C:\\Program Files\\Cakewalk\\Cakewalk Core\\Cakewalk.exe", "", "", H::CakewalkByBandlab, 0},
      {"C:\\Program Files\\Renoise 3.4.3\\Renoise.exe", "", "", H::Renoise, 0},
      {"C:\\Program Files\\Propellerhead\\Reason 12\\Reason.exe", "", "", H::Reason, 0},
      {"C:\\Program Files\\Blackmagic Design\\DaVinci Resolve\\Resolve.exe", "", "", H::DaVinciResolve, 0},
      {"C:\\Program Files\\Adobe\\Adobe Audition 2024\\Adobe Audition.exe", "", "", H::AdobeAudition, 0},
      {"C:\\Program Files\\Adobe\\Adobe Premiere Pro 2024\\Adobe Premiere Pro.exe", "", "", H::AdobePremierePro, 0},
      {"C:\\Program Files\\Native Instruments\\Maschine 2\\Maschine 2.exe", "", "", H::Maschine, 2},
      {"C:\\Program Files\\Vienna Ensemble Pro\\Vienna Ensemble Pro.exe", "", "", H::ViennaEnsemblePro, 0},
      {"/usr/bin/pluginval", "", "", H::Pluginval, 0},
      {"/usr/local/bin/clap-validator", "", "", H::ClapValidator, 0},
      {"C:\\Program Files\\Audacity\\Audacity.exe", "", "", H::Audacity, 0},
      {"/usr/bin/carla", "", "", H::Carla, 0},
      {"C:\\Users\\me\\Desktop\\MySynth.exe", "", "Sonore Standalone", H::SonoreStandalone, 0},
      // The standalone's executable is named after its PLUGIN, so the name
      // can be anything -- a host's name included. Its own report wins.
      {"C:\\Users\\me\\Desktop\\Sonar Delay.exe", "", "Sonore Standalone", H::SonoreStandalone, 0},
      {"/home/me/bin/Reason Compressor", "", "Sonore Standalone", H::SonoreStandalone, 0},
      {"C:\\Apps\\Waveform Shaper.exe", "", "Sonore Standalone", H::SonoreStandalone, 0},
      {"/Applications/Resolver.app/Contents/MacOS/Resolver", "com.example.resolver", "Sonore Standalone",
       H::SonoreStandalone, 0},
      {"/usr/bin/some-host", "", "REAPER", H::Reaper, 0},
      {"/usr/bin/some-host", "", "Bitwig Studio", H::BitwigStudio, 0},
      {"C:\\tools\\mystery.exe", "", "", H::UnknownHost, 0},
  };
  int wrong = 0;
  for (const Case& c : cases) {
    // Classified as given, not read from disk -- these paths are not on this
    // machine, and a test of the rules must not depend on what is installed.
    bool bridged = false;
    const H::HostType got = H::classify(c.path, c.bundle, c.reported, &bridged);
    const int major = H::majorVersionOf(std::string(c.path).substr(std::string(c.path).find_last_of("/\\") + 1));
    if (got != c.expect || (c.major && major != c.major)) {
      ++wrong;
      std::snprintf(msg, sizeof(msg), "%s -> %s (want %s), major %d", c.path, H::describe(got),
                    H::describe(c.expect), major);
      check(false, msg);
    }
  }
  std::snprintf(msg, sizeof(msg), "%d executables, bundles and reported names classified as expected",
                (int) (sizeof(cases) / sizeof(cases[0])) - wrong);
  check(wrong == 0, msg);

  const H cubase = H::fromProcess("C:\\nowhere\\Steinberg\\Cubase 13\\Cubase13.exe");
  check(cubase.isCubase() && cubase.isSteinberg() && cubase.isCubase7orLater() &&
            cubase.getMajorVersion() == 13 && std::strcmp(cubase.getHostDescription(), "Cubase") == 0,
        "Cubase 13: the checks, the version from its name, the description");
  check(H::fromProcess("C:\\nowhere\\FL Studio\\FL64.exe").getMajorVersion() == 0,
        "FL64.exe is not version 64 of anything");
  const H bridge = H::fromProcess("C:\\nowhere\\Steinberg\\Cubase 5\\VSTBridgeApp.exe");
  check(bridge.isCubaseBridged(), "Cubase's VSTBridgeApp is Cubase, bridged");
  const H wavelab = H::fromProcess("C:\\nowhere\\WaveLab 6\\WaveLab6.exe");
  check(wavelab.isWavelab() && wavelab.isWavelabLegacy(), "WaveLab 6 is legacy");
  const H mixbus = H::fromProcess("/opt/Mixbus10/bin/mixbus10");
  check(mixbus.isArdour() && mixbus.isMixbus(), "Mixbus is Ardour as far as quirks go");
  const H waveform = H::fromProcess("C:\\x\\Waveform 13.exe");
  check(waveform.isTracktion() && waveform.type == H::TracktionWaveform, "Waveform is Tracktion");
  const H reported = H::fromProcess("/usr/bin/mystery", "", "Some Host", "2.1");
  check(std::strcmp(reported.getHostDescription(), "Some Host") == 0 && reported.getHostVersion() == "2.1",
        "an unknown host is described by the name and version it reported");

#if defined(_WIN32)
  // A real executable's version resource, read and not run.
  const char* reaper = "C:\\Program Files\\REAPER (x64)\\reaper.exe";
  if (std::filesystem::exists(reaper)) {
    const H real = H::fromProcess(reaper);
    std::snprintf(msg, sizeof(msg), "the installed REAPER: %s %s (major %d)", real.getHostDescription(),
                  real.getHostVersion().c_str(), real.getMajorVersion());
    check(real.isReaper() && !real.getHostVersion().empty() && real.getMajorVersion() >= 1, msg);
  } else {
    std::printf("  --   REAPER is not installed here; its version resource was not read\n");
  }
  char system[MAX_PATH] = {};
  GetSystemDirectoryA(system, MAX_PATH);
  const std::string notepad = std::string(system) + "\\notepad.exe";
  const H unknown = H::fromProcess(notepad);
  std::snprintf(msg, sizeof(msg), "an unknown executable keeps its product name: \"%s\" %s",
                unknown.getHostDescription(), unknown.getHostVersion().c_str());
  check(unknown.type == H::UnknownHost && std::strcmp(unknown.getHostDescription(), "Unknown") != 0 &&
            !unknown.getHostVersion().empty(),
        msg);
#endif

  // The plugin format, from the binary the code was loaded from.
  struct FormatCase {
    const char* module;
    const char* exe;
    H::PluginFormat expect;
  };
  const FormatCase formats[] = {
      {"C:\\Program Files\\Common Files\\VST3\\Gain.vst3\\Contents\\x86_64-win\\Gain.vst3",
       "C:\\REAPER\\reaper.exe", H::PluginFormat::Vst3},
      {"/home/u/.vst3/Gain.vst3/Contents/x86_64-linux/Gain.so", "/usr/bin/reaper", H::PluginFormat::Vst3},
      {"C:\\Program Files\\Common Files\\CLAP\\Gain.clap", "C:\\REAPER\\reaper.exe", H::PluginFormat::Clap},
      {"/Users/u/Library/Audio/Plug-Ins/CLAP/Gain.clap/Contents/MacOS/Gain", "/Applications/REAPER.app/Contents/MacOS/REAPER",
       H::PluginFormat::Clap},
      {"/Library/Audio/Plug-Ins/Components/Gain.component/Contents/MacOS/Gain",
       "/Applications/Logic Pro X.app/Contents/MacOS/Logic Pro X", H::PluginFormat::AudioUnit},
      {"/Applications/Gain.app/Contents/PlugIns/Gain.appex/Contents/MacOS/Gain", "/x", H::PluginFormat::AudioUnitV3},
      {"/usr/lib/lv2/gain.lv2/gain.so", "/usr/bin/ardour8", H::PluginFormat::Lv2},
      {"C:\\Apps\\Gain.exe", "C:\\Apps\\Gain.exe", H::PluginFormat::Standalone},
      {"/usr/lib/libsomething.so", "/usr/bin/host", H::PluginFormat::Undefined},
  };
  int formatWrong = 0;
  for (const FormatCase& f : formats)
    if (H::pluginFormatFromModulePath(f.module, f.exe) != f.expect) {
      ++formatWrong;
      std::snprintf(msg, sizeof(msg), "%s -> %s", f.module,
                    H::getPluginFormatName(H::pluginFormatFromModulePath(f.module, f.exe)));
      check(false, msg);
    }
  check(formatWrong == 0, "VST3, CLAP (file and bundle), AU, AUv3, LV2, standalone and none, from the module path");

  // Pro Tools' own: a bundle whose Windows binary carries the extension too.
  const char* const aax[] = {
      "C:\\Program Files\\Common Files\\Avid\\Audio\\Plug-Ins\\Gain.aaxplugin\\Contents\\x64\\Gain.aaxplugin",
      "/Library/Application Support/Avid/Audio/Plug-Ins/Gain.aaxplugin/Contents/MacOS/Gain",
  };
  for (const char* module : aax) {
    const char* name = H::getPluginFormatName(H::pluginFormatFromModulePath(module, "/x"));
    std::snprintf(msg, sizeof(msg), "%s is an AAX plugin (%s)", module, name);
    check(std::string(name) == "AAX", msg);
  }

  // This process: an executable that is no host anybody named.
  const H self;
  std::snprintf(msg, sizeof(msg), "this process is \"%s\" at %s, loaded as %s", self.getHostDescription(),
                self.getHostPath().c_str(), H::getPluginFormatName(H::getPluginLoadedAs()));
  check(!self.getHostPath().empty() && self.getHostPath().find("plugin_state") != std::string::npos &&
            H::getPluginLoadedAs() == H::PluginFormat::Standalone,
        msg);
  HostInfo info;
  info.name = "Sonore Standalone";
  info.version = "1.0.0";
  const H fromInfo(info);
  check(fromInfo.isSonoreStandalone(), "a HostInfo naming the standalone classifies as it");
}

// ── LADSPA ──────────────────────────────────────────────────────────────────

static void testLadspa(const std::string& library) {
  std::printf("\n-- LADSPA --\n");
  char msg[512];
  using namespace sonore::host;

  // The hint rules, without a plugin.
  {
    ladspa::PortRangeHint low{ladspa::kHintBoundedBelow | ladspa::kHintBoundedAbove |
                                  ladspa::kHintLogarithmic | ladspa::kHintDefaultLow,
                              10.0f, 1000.0f};
    const HostedParam p = LadspaPlugin::describePort(low, 48000.0);
    std::snprintf(msg, sizeof(msg), "a logarithmic LOW default is geometric: %.4f (10^1.5 = 31.6228)",
                  p.defaultValue);
    check(approx(p.defaultValue, std::pow(10.0, 1.5), 1e-3), msg);
    ladspa::PortRangeHint mid{ladspa::kHintBoundedBelow | ladspa::kHintBoundedAbove | ladspa::kHintDefaultMiddle,
                              -1.0f, 3.0f};
    check(approx(LadspaPlugin::describePort(mid, 48000.0).defaultValue, 1.0), "a linear MIDDLE is the mean");
    ladspa::PortRangeHint rate{ladspa::kHintBoundedBelow | ladspa::kHintBoundedAbove |
                                   ladspa::kHintSampleRate | ladspa::kHintDefaultMaximum,
                               0.0f, 0.5f};
    const HostedParam r = LadspaPlugin::describePort(rate, 44100.0);
    check(approx(r.maxValue, 22050.0) && approx(r.defaultValue, 22050.0),
          "rate-relative bounds are multiplied by the rate");
    ladspa::PortRangeHint toggle{ladspa::kHintToggled | ladspa::kHintDefault1, 0.0f, 0.0f};
    const HostedParam tg = LadspaPlugin::describePort(toggle, 48000.0);
    check(tg.stepped && tg.minValue == 0.0 && tg.maxValue == 1.0 && tg.defaultValue == 1.0,
          "a toggle is 0..1, stepped, defaulting on");
    ladspa::PortRangeHint open{ladspa::kHintBoundedBelow | ladspa::kHintDefault440, 20.0f, 0.0f};
    const HostedParam o = LadspaPlugin::describePort(open, 48000.0);
    check(o.minValue == 20.0 && o.maxValue > o.minValue && o.defaultValue == o.maxValue,
          "a range bounded on one side gets the other, and the default stays inside it");
  }

  check(LADSPAPluginFormat::fileMightContainThisPluginType(library), "the test library has a LADSPA extension");
  const std::vector<PluginDescription> found = describeFile(library);
  std::snprintf(msg, sizeof(msg), "describeFile finds the library's %d plugins", (int) found.size());
  check(found.size() == 2, msg);
  if (found.size() != 2) return;
  check(found[0].format == "LADSPA" && found[0].id == "4242001" && found[0].name == "Sonore Test Gain" &&
            found[0].vendor == "Sonore SDK tests" &&
            found[0].features.find("label=sonore_test_gain") != std::string::npos,
        "described: format, unique id, name, maker, label");

  // ── The gain, loaded and processing ──
  {
    std::unique_ptr<HostedPlugin> gain = loadPlugin(found[0]);
    check(gain && gain->isValid(), "loadPlugin loads a LADSPA description");
    if (!gain) return;
    check(gain->numParameters() == 2 && gain->parameter(0).name == "Gain (dB)" &&
              gain->parameter(0).minValue == -60.0 && gain->parameter(0).maxValue == 24.0 &&
              gain->parameter(1).stepped,
          "two control inputs: the gain's bounds, the invert a switch");
    check(gain->hasAudioInput() && !gain->acceptsMidi() && !gain->hasEditor() && !gain->hasBypass() &&
              gain->numPresets() == 0,
          "audio in, and none of what LADSPA does not have");
    check(!gain->prepare(1.0e20, 256, 2) && !gain->prepare(HUGE_VAL, 256, 2),
          "a rate past LADSPA's unsigned long is refused, not cast");
    check(gain->prepare(48000.0, 256, 2), "prepare instantiates and activates");
    gain->setParameterValue(0, -6.0);
    std::vector<float> l(256), r(256);
    for (int i = 0; i < 256; ++i) {
      l[(size_t) i] = std::sin((float) i * 0.1f);
      r[(size_t) i] = 0.25f;
    }
    const std::vector<float> dry = l;
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 256);
    gain->process(io);
    const double g = std::pow(10.0, -6.0 / 20.0);
    double worst = 0.0;
    for (int i = 0; i < 256; ++i) worst = (std::max)(worst, std::fabs((double) l[(size_t) i] - dry[(size_t) i] * g));
    std::snprintf(msg, sizeof(msg), "-6 dB through the plugin: worst error %.2e", worst);
    check(worst < 1e-6, msg);
    check(approx(r[100], l[100]), "a mono plugin on a stereo bus is heard on both sides");
    gain->setParameterValue(1, 1.0);
    gain->setParameterValue(0, 0.0);
    std::fill(l.begin(), l.end(), 0.5f);
    gain->process(io);
    check(approx(l[7], -0.5), "the toggle inverts");

    std::vector<uint8_t> state;
    check(gain->saveState(state) && !state.empty(), "the control values save");
    std::unique_ptr<HostedPlugin> again = loadPlugin(found[0]);
    check(again && again->loadState(state.data(), state.size()) && again->parameterValue(1) == 1.0 &&
              again->parameterValue(0) == 0.0,
          "and restore into another instance");
    std::vector<uint8_t> broken = state;
    broken.pop_back();
    check(!again->loadState(broken.data(), broken.size()), "a truncated state is refused");
    std::vector<std::pair<uint32_t, float>> decoded;
    check(LadspaPlugin::decodeState(state.data(), state.size(), &decoded) && decoded.size() == 2 &&
              decoded[0].first == 0 && decoded[1].first == 1,
          "the blob is keyed by port index");
    gain->setParameterValue(0, 1000.0);
    check(gain->parameterValue(0) == 24.0, "a value past the bound is clamped");
    gain->release();
  }

  // ── The stereo one: latency, integers, rate-relative bounds ──
  {
    std::unique_ptr<HostedPlugin> st = loadPlugin(found[1]);
    check(st && st->numParameters() == 2, "the second plugin of the library loads by its own id");
    if (!st) return;
    check(st->prepare(44100.0, 128, 2), "prepared at 44.1 kHz");
    std::snprintf(msg, sizeof(msg), "the \"latency\" output port is the latency: %u", st->latencySamples());
    check(st->latencySamples() == 64, msg);
    const HostedParam& corner = st->parameter(1);
    std::snprintf(msg, sizeof(msg), "the corner's bounds follow the rate: %.2f..%.1f Hz, default %.2f",
                  corner.minValue, corner.maxValue, corner.defaultValue);
    check(approx(corner.maxValue, 0.25 * 44100.0, 0.01) && approx(corner.minValue, 0.0001 * 44100.0, 1e-3) &&
              corner.defaultValue > corner.minValue && corner.defaultValue < corner.maxValue / 10.0,
          msg);
    // A session saved at 96 kHz, restored before anybody has named a rate, and
    // a default that follows the rate while nobody has set the control.
    {
      const double fresh = st->parameterValue(1), at44 = corner.defaultValue;
      std::unique_ptr<HostedPlugin> high = loadPlugin(found[1]);
      high->prepare(96000.0, 128, 2);
      const double followed = high->parameterValue(1);
      const bool same = approx(followed, high->parameter(1).defaultValue, 1e-3);
      high->setParameterValue(1, 23000.0);
      std::vector<uint8_t> session;
      high->saveState(session);
      std::unique_ptr<HostedPlugin> reopened = loadPlugin(found[1]);
      const bool read = reopened->loadState(session.data(), session.size());
      reopened->prepare(96000.0, 128, 2);
      const double kept = reopened->parameterValue(1);
      reopened->prepare(44100.0, 128, 2);
      const double held = reopened->parameterValue(1);
      reopened->prepare(96000.0, 128, 2);
      std::snprintf(msg, sizeof(msg), "a corner nobody set follows its default (%.2f, %.2f at 96 kHz); one saved "
                    "at 23000 there is that again (%.0f, %.0f at 44.1 kHz, then %.0f)", fresh, followed, kept, held,
                    reopened->parameterValue(1));
      check(approx(fresh, at44, 1e-3) && same && followed > fresh && read && kept == 23000.0 &&
                approx(held, 11025.0, 0.01) && reopened->parameterValue(1) == 23000.0 &&
                reopened->takeParameterInfoChanged() && !reopened->takeParameterInfoChanged(),
            msg);
    }
    check(st->parameter(0).stepped && st->parameterValue(0) == 5.0 && st->parameterText(0, 5.0) == "5",
          "an integer control: stepped, MIDDLE of 1..8 rounded, printed whole");
    std::vector<float> l(128, 0.3f), r(128, -0.7f);
    float* ch[2] = {l.data(), r.data()};
    AudioBlock<float> io(ch, 2, 128);
    st->process(io);
    check(approx(l[50], 0.3) && approx(r[50], -0.7), "stereo in, stereo out, channels kept apart");
    std::vector<float> big(512);
    float* bch[2] = {big.data(), big.data()};
    AudioBlock<float> tooLong(bch, 2, 512);
    big[0] = 9.0f;
    st->process(tooLong);
    check(big[0] == 9.0f, "a block longer than prepared is left alone, not overrun");
  }

  // ── A port that is audio AND control ──
  // The library offers it only while this variable is set. Loaded, the port
  // was filed as audio and then connected to one control float, and the
  // plugin's first run wrote its whole block past it, into the host's heap.
  {
    auto offerMalformed = [](bool on) {
#if defined(_WIN32)
      SetEnvironmentVariableA("SONORE_LADSPA_TEST_MALFORMED", on ? "1" : nullptr);
#else
      if (on) setenv("SONORE_LADSPA_TEST_MALFORMED", "1", 1);
      else unsetenv("SONORE_LADSPA_TEST_MALFORMED");
#endif
    };
    offerMalformed(true);
    const std::vector<PluginDescription> withBad = describeFile(library);
    std::unique_ptr<HostedPlugin> bad = withBad.size() == 3 ? loadPlugin(withBad[2]) : nullptr;
    offerMalformed(false);
    check(withBad.size() == 3 && withBad[2].id == "4242003", "the malformed plugin is offered on request");
    check(withBad.size() == 3 && !bad,
          "a port declared both audio and control is refused, not connected to one float");
  }
}

// ── The plugin list ─────────────────────────────────────────────────────────

static void testPluginList(const std::string& library) {
  std::printf("\n-- plugin list --\n");
  namespace fs = std::filesystem;
  using namespace sonore::host;
  char msg[512];

  const fs::path dir = fs::path(sonoretest::tempDir()) / "ladspa-folder";
  std::error_code ec;
  fs::create_directories(dir, ec);
#if defined(_WIN32)
  const char* ext = ".dll";
#else
  const char* ext = ".so";
#endif
  const std::string good = (dir / (std::string("a_gain") + ext)).string();
  const std::string crasher = (dir / (std::string("crasher") + ext)).string();
  const std::string junk = (dir / (std::string("notaplugin") + ext)).string();
  fs::copy_file(library, good, fs::copy_options::overwrite_existing, ec);
  { std::ofstream(crasher, std::ios::binary) << "this file pretends to crash whoever loads it"; }
  { std::ofstream(junk, std::ios::binary) << "MZ but not really"; }
  const std::string cachePath = (fs::path(sonoretest::tempDir()) / "plugins.cache").string();

  // The run before this one died inside crasher: its dead man's mark is on disk.
  {
    std::ofstream out(cachePath, std::ios::binary);
    out << "SONORE-PLUGIN-CACHE-1\nSCANNING\t" << crasher << "\t0\n";
  }
  PluginCache cache;
  check(cache.load(cachePath.c_str()) && cache.crashedOn() == crasher,
        "a cache whose last scan never finished names the file it died in");
  const std::vector<std::string> files = LADSPAPluginFormat::filesIn(dir.string());
  check(files.size() == 3, "LADSPAPluginFormat::filesIn lists the folder's three libraries");
#if defined(_WIN32)
  // In a folder too deep for Windows without the long-path prefix.
  {
    std::string deep = (fs::path(sonoretest::tempDir()) / "deep").string();
    sonore::pathio::makeDirectory(deep.c_str());
    while (deep.size() < 270) {
      deep += "\\a-folder-name-long-enough-to-matter";
      sonore::pathio::makeDirectory(deep.c_str());
    }
    for (const char* leaf : {"\\a.dll", "\\b.clap"})
      if (std::FILE* f = sonore::pathio::open((deep + leaf).c_str(), "wb")) std::fclose(f);
    check(LADSPAPluginFormat::filesIn(deep).size() == 1 && pluginFilesIn(deep).size() == 1,
          "...and plugins in a folder of 270 characters are found");
  }
#endif
  const std::vector<PluginDescription> found = scanFilesCached(files, cache, cachePath.c_str());
  std::snprintf(msg, sizeof(msg), "the scan finds %d plugins and blacklists the crasher without opening it",
                (int) found.size());
  check(found.size() == 2 && cache.isBlacklisted(crasher) && cache.plugins().size() == 2, msg);
  check(cache.isUpToDate(junk) && cache.knownFor(junk).empty(),
        "a library that is not a plugin is remembered as empty, so it is not reopened");
  // A plugin named with a tab -- legal outside Windows -- dies mid-scan. The
  // mark is written with the tab as a space, and matched nothing: the plugin
  // was loaded again, and killed the host again, on every start.
  {
    const std::string tabbedCache = (fs::path(sonoretest::tempDir()) / "tabbed.cache").string();
    const std::string tabbed = "/plugins/evil\tname.so";
    PluginCache dying;
    dying.beginScanning(tabbedCache.c_str(), tabbed);
    PluginCache next;
    next.load(tabbedCache.c_str());
    scanFilesCached({tabbed}, next, tabbedCache.c_str());
    check(next.isBlacklisted(tabbed), "a plugin with a tab in its path is blacklisted after it kills a scan");
  }

#if defined(_WIN32)
  // The cache held shut for a moment, by a scanner or a backup, with the
  // system timer at the millisecond a DAW sets it to.
  {
    using Period = UINT(WINAPI*)(UINT);
    const HMODULE winmm = LoadLibraryW(L"winmm.dll");
    const Period begin = winmm ? (Period) (void*) GetProcAddress(winmm, "timeBeginPeriod") : nullptr;
    const Period end = winmm ? (Period) (void*) GetProcAddress(winmm, "timeEndPeriod") : nullptr;
    if (begin) begin(1);
    const std::string shut = (fs::path(sonoretest::tempDir()) / "held.cache").string(); // its own: it is written to
    fs::copy_file(cachePath, shut, fs::copy_options::overwrite_existing, ec);
    const auto during = [](const std::string& file, const std::function<bool()>& what) {
      const HANDLE held = CreateFileW(fs::path(file).wstring().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
      std::thread scanner([held] {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        CloseHandle(held);
      });
      const bool ok = what();
      scanner.join();
      return held != INVALID_HANDLE_VALUE && ok;
    };
    PluginCache started;
    check(during(shut, [&] { return started.load(shut.c_str()); }) && started.isBlacklisted(crasher) &&
              started.plugins().size() == 2,
          "a cache held shut for a moment is waited for: its plugins and its blacklist are not lost");
    started.blacklistPath("C:/plugins/other.dll"); // something to write
    check(during(shut, [&] { return started.save(shut.c_str()); }), "and so is one to be written");
    const std::string settings = (fs::path(sonoretest::tempDir()) / "held.settings").string();
    const std::vector<uint8_t> one{1, 2, 3}, two{4, 5};
    const bool first = sonore::detail::writeFileAtomically(settings, one);
    check(first && during(settings, [&] { return sonore::detail::writeFileAtomically(settings, two); }),
          "and settings, as long in a DAW as anywhere");
    if (end) end(1);
    if (winmm) FreeLibrary(winmm);
  }

  // The junk library again, with the process allowing Windows' hard-error
  // boxes, as a process started by ctest (or a DAW) may. LoadLibrary raised
  // "Bad Image" -- modal, invisible from a service or a test runner -- and
  // the scan waited on it for half an hour. openLib turns them off for its
  // own call; on a thread with a deadline, so a regression fails, not hangs.
  {
    const UINT previous = SetErrorMode(0);
    std::atomic<int> state{0}; // 0 running, 1 returned null, 2 returned a handle
    std::thread loader([&] {
      host::detail::LibHandle h = host::detail::openLib(junk.c_str());
      state = h ? 2 : 1;
      if (h) host::detail::closeLib(h);
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (state == 0 && std::chrono::steady_clock::now() < until)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const bool returned = state != 0;
    check(returned && state == 1, "a corrupt library fails to open at once, with no hard-error box to wait on");
    SetErrorMode(previous);
    if (returned) loader.join();
    else {
      loader.detach();
      std::printf("  (the loader is still inside LoadLibrary; exiting)\n");
      std::fflush(stdout);
      std::_Exit(1);
    }
  }
#endif

  // Saved after the scan, and read back by somebody else.
  PluginCache reread;
  check(reread.load(cachePath.c_str()) && reread.plugins().size() == 2 && reread.isBlacklisted(crasher) &&
            reread.crashedOn().empty(),
        "the list saves and restores: plugins, blacklist, and no stale crash mark");

  // ── The component over it ──
  // Three of other formats, described by hand, so the columns have something
  // to sort: they need not exist to be listed.
  PluginDescription zeta;
  zeta.path = "C:/plugins/Zeta.clap";
  zeta.format = "CLAP";
  zeta.id = "com.acme.zeta";
  zeta.name = "Zeta Verb";
  zeta.vendor = "Acme";
  zeta.features = "audio-effect;reverb;stereo";
  PluginDescription alpha;
  alpha.path = "C:/plugins/Alpha.vst3";
  alpha.format = "VST3";
  alpha.id = "00112233445566778899AABBCCDDEEFF";
  alpha.name = "alpha synth";
  alpha.vendor = "Zed";
  alpha.features = "Instrument|Synth";
  alpha.isInstrument = true;
  PluginDescription mid;
  mid.path = "/usr/lib/lv2/mid.lv2";
  mid.format = "LV2";
  mid.id = "urn:mid";
  mid.name = "Mid Delay";
  mid.vendor = "Beta";
  mid.features = "http://lv2plug.in/ns/lv2core#DelayPlugin";
  reread.remember(zeta.path, {zeta});
  reread.remember(alpha.path, {alpha});
  reread.remember(mid.path, {mid});

  gfx::PluginListComponent list(reread, cachePath);
  list.setBounds({0.0f, 0.0f, 600.0f, 260.0f});
  check(list.numRows() == 6, "five plugins and one blacklisted file, one row each");
  auto column = [&](int c) {
    std::string s;
    for (int r = 0; r < list.numRows(); ++r) s += list.cellText(r, c) + (r + 1 < list.numRows() ? "," : "");
    return s;
  };
  std::snprintf(msg, sizeof(msg), "sorted by name, case-blind, blacklisted last: %s", column(0).c_str());
  check(column(0) == "alpha synth,Mid Delay,Sonore Test Gain,Sonore Test Stereo,Zeta Verb,crasher" +
                         std::string(ext),
        msg);
  std::snprintf(msg, sizeof(msg), "categories from each format's words: %s", column(2).c_str());
  check(column(2) == "Instrument,Delay,Effect,Effect,Reverb,Blacklisted", msg);
  check(column(1) == "VST3,LV2,LADSPA,LADSPA,CLAP,", "the format column");

  gfx::Component root;
  root.setBounds({0.0f, 0.0f, 600.0f, 260.0f});
  root.addChild(&list);
  gfx::MouseRouter router(root);
  const float manufacturerX = list.table().columnX(gfx::PluginListComponent::kManufacturerColumn) + 20.0f;
  router.mouseDown({manufacturerX, 10.0f});
  router.mouseUp({manufacturerX, 10.0f});
  std::snprintf(msg, sizeof(msg), "clicking Manufacturer sorts by it: %s", column(3).c_str());
  check(column(3) == "Acme,Beta,Sonore SDK tests,Sonore SDK tests,Zed,", msg);
  router.mouseDown({manufacturerX, 10.0f});
  router.mouseUp({manufacturerX, 10.0f});
  check(column(3) == "Zed,Sonore SDK tests,Sonore SDK tests,Beta,Acme,", "clicking it again reverses it");
  check(list.cellText(5, 0) == "crasher" + std::string(ext), "and the blacklisted file stays at the bottom");

  // ── Painted ──
  {
    auto face = gfx::systemTypeface();
    if (face) list.setFont(gfx::Font(face, 13.0f));
    list.table().setFont(face ? gfx::Font(face, 13.0f) : gfx::Font());
    gfx::Bitmap bmp(600, 260);
    bmp.clear(gfx::Colour::fromRGB(0x000000));
    gfx::Graphics g(bmp);
    root.paintTree(g);
    auto inkIn = [&](int x0, int y0, int x1, int y1) {
      // Pixels that differ from the row's own background, sampled at its
      // left edge where no text is drawn.
      const gfx::PremulColour bg = bmp.pixelAt(x0, y0);
      int n = 0;
      for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
          const gfx::PremulColour p = bmp.pixelAt(x, y);
          if (std::abs((int) p.r - (int) bg.r) + std::abs((int) p.g - (int) bg.g) + std::abs((int) p.b - (int) bg.b) > 60) ++n;
        }
      return n;
    };
    const float header = list.table().headerHeight();
    const float row = list.table().rowHeight();
    const int nameInk = inkIn(1, (int) (header + 1), 200, (int) (header + row - 1));
    const int emptyFormatInk = inkIn((int) list.table().columnX(1) + 2, (int) (header + 5 * row + 1),
                                     (int) list.table().columnX(2) - 2, (int) (header + 6 * row - 1));
    std::snprintf(msg, sizeof(msg), "painted: the first row's name has ink (%d px), the blacklisted row's empty format cell none (%d px)",
                  nameInk, emptyFormatInk);
    check(face == nullptr || (nameInk > 30 && emptyFormatInk == 0), msg);
    const int buttonInk = inkIn(7, 260 - 27, 96, 260 - 3);
    check(buttonInk > 0, "the Scan and Remove buttons are drawn below the table");
  }

  // ── The selection is a plugin, not a row number ──
  {
    auto chosen = [&]() {
      const PluginDescription* d = list.pluginForRow(list.table().selectedRow());
      return d ? d->name : std::string("none");
    };
    list.table().setSelectedRow(3);
    const std::string before = chosen();
    list.sortBy(gfx::PluginListComponent::kNameColumn, true);
    const std::string byName = chosen();
    const int moved = list.table().selectedRow();
    list.sortBy(gfx::PluginListComponent::kManufacturerColumn, false);
    std::snprintf(msg, sizeof(msg), "%s stays selected when a header is clicked (%s, row %d, then %s)", before.c_str(),
                  byName.c_str(), moved, chosen().c_str());
    check(before != "none" && byName == before && chosen() == before && moved != 3, msg);
    PluginDescription added = mid;
    added.name = "Aaa First";
    added.vendor = "Zzz";
    added.path = (dir / "added.lv2").string();
    added.id = "added";
    reread.remember(added.path, {added});
    list.refresh();
    const std::string withOneMore = chosen();
    reread.removePlugin(added.path, added.id);
    // Painted before anybody says refresh().
    check(list.cellText(list.numRows() - 1, 0) == "crasher" + std::string(ext) && !list.cellText(4, 0).empty(),
          "a list that shrank underneath is still safe to paint");
    for (int r = 0; r < list.numRows(); ++r) list.cellText(r, 3);
    list.refresh();
    check(withOneMore == before && chosen() == before, "and when a plugin comes or goes above it");
    // One that will not load is taken off the list, and then named to the user.
    PluginDescription broken = mid;
    broken.path = (dir / "broken.lv2").string();
    broken.id = "broken";
    broken.name = "A plugin that will not load, by its full name";
    reread.remember(broken.path, {broken});
    list.refresh();
    std::string named;
    list.onPluginChosen = [&](const PluginDescription& d) {
      reread.remember(d.path, {});
      list.refresh();
      named = d.name + " (" + d.id + ")";
    };
    for (int r = 0; r < list.numRows(); ++r)
      if (list.cellText(r, 0) == broken.name) list.table().setSelectedRow(r);
    router.setFocus(&list.table());
    router.keyPressed(gfx::KeyPress{gfx::KeyPress::Return});
    list.onPluginChosen = nullptr;
    std::snprintf(msg, sizeof(msg), "one taken off the list as it is chosen is still described: %s", named.c_str());
    check(named == broken.name + " (broken)", msg);
    list.table().setSelectedRow(-1);
    list.table().setSelectedRow(0);
    const PluginDescription first = *list.pluginForRow(0);
    reread.removePlugin(first.path, first.id);
    list.refresh();
    check(list.table().selectedRow() == -1, "one that has gone leaves nothing selected, not its neighbour");
    reread.remember(first.path, {first});
    list.refresh();
  }

  // ── Remove, forgive, rescan ──
  list.table().setSelectedRow(4); // in reverse-manufacturer order: Acme's Zeta Verb is last of the plugins
  check(list.pluginForRow(4) && list.pluginForRow(4)->name == "Zeta Verb", "row 4 is Zeta Verb");
  check(list.removeSelected() && list.numRows() == 5, "Remove takes the selected plugin off the list");
  PluginCache afterRemove;
  afterRemove.load(cachePath.c_str());
  bool zetaGone = true;
  for (const auto& d : afterRemove.plugins()) zetaGone = zetaGone && d.name != "Zeta Verb";
  check(zetaGone, "and the change is on disk at once");

  // A LADSPA plugin removed comes back when its file is scanned again.
  int gainRow = -1;
  for (int r = 0; r < list.numRows(); ++r)
    if (list.cellText(r, 0) == "Sonore Test Gain") gainRow = r;
  check(gainRow >= 0 && list.removeRow(gainRow) && list.numRows() == 4, "removing the gain");
  list.scanFor({dir.string()});
  int back = 0;
  for (int r = 0; r < list.numRows(); ++r) back += list.cellText(r, 0) == "Sonore Test Gain" ? 1 : 0;
  check(back == 1 && list.numRows() == 5, "a rescan brings it back, once, without reopening the crasher");

  const int crasherRow = list.numRows() - 1;
  check(list.rowIsBlacklisted(crasherRow) && list.removeRow(crasherRow) && !reread.isBlacklisted(crasher),
        "removing a blacklisted row forgives the file");
  const bool wasKnown = reread.isUpToDate(junk);
  list.clearList();
  check(list.numRows() == 0 && reread.plugins().empty(), "clear list empties it");
  check(wasKnown && !reread.isUpToDate(junk), "...and the next scan opens every file again, those that had none too");

  // Stale files: a plugin whose library has gone is found and removed.
  list.scanFor({dir.string()});
  fs::remove(junk, ec);
  PluginDescription ghost;
  ghost.path = (dir / "ghost.clap").string();
  ghost.format = "CLAP";
  ghost.id = "ghost";
  ghost.name = "Ghost";
  reread.remember(ghost.path, {ghost});
  list.refresh();
  check(list.removeMissing() == 1 && list.numRows() == 2, "removeMissing drops the plugin whose file is gone");
}

// ── What the scan cache answers when the files under it change ───────────────

/** In the environment of the process, where a library with a C runtime of its
 *  own looks. Null takes it out. */
static void setProcessVar(const char* name, const char* value) {
#if defined(_WIN32)
  SetEnvironmentVariableA(name, value);
#else
  if (value) setenv(name, value, 1);
  else unsetenv(name);
#endif
}

/** Settings and a cache kept elsewhere, in a synced or versioned folder, with a
 *  link to them where they are looked for. Each save put a plain file in place
 *  of the link. */
static void testSavedThroughLinks() {
  std::printf("\n-- saved through a link --\n");
  namespace fs = std::filesystem;
  const fs::path here = fs::path(sonoretest::tempDir()) / "links", kept = here / "kept";
  std::error_code ec;
  fs::create_directories(kept, ec);
  const std::vector<uint8_t> one{1, 2, 3}, two{4, 5};
  const auto save = [](const fs::path& p, const std::vector<uint8_t>& bytes) {
    return sonore::detail::writeFileAtomically(p.string(), bytes);
  };
  const auto holds = [](const fs::path& p, const std::vector<uint8_t>& bytes) {
    std::ifstream in(p, std::ios::binary);
    return in.good() && std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {}) == bytes;
  };
  const auto files = [](const fs::path& folder) {
    std::error_code failed;
    return (int) std::distance(fs::directory_iterator(folder, failed), fs::directory_iterator());
  };
  save(kept / "a.dat", one);
  fs::create_symlink(fs::path("kept") / "a.dat", here / "a.dat", ec);
  if (ec) {
    std::printf("  SKIPPED: this user may make no links (%s)\n", ec.message().c_str());
    return;
  }
  check(save(here / "a.dat", two) && fs::is_symlink(here / "a.dat") && holds(kept / "a.dat", two) && files(kept) == 1 &&
            files(here) == 2,
        "a save through a link writes the file it leads to, and nothing beside either");
  fs::create_symlink(fs::absolute(here / "a.dat"), here / "b.dat", ec);
  check(save(here / "b.dat", one) && fs::is_symlink(here / "b.dat") && fs::is_symlink(here / "a.dat") &&
            holds(kept / "a.dat", one),
        "...and through a link to a link");
  fs::create_symlink(fs::path("kept") / "new.dat", here / "new.dat", ec);
  check(save(here / "new.dat", two) && fs::is_symlink(here / "new.dat") && holds(kept / "new.dat", two) &&
            files(kept) == 2,
        "...and one to a file that is not there yet makes it");
  fs::create_symlink(fs::path("missing") / "a.dat", here / "lost.dat", ec);
  check(!save(here / "lost.dat", two) && fs::is_symlink(here / "lost.dat") && !fs::exists(here / "missing"),
        "where its folder is not there, the save fails and the link stays");
  fs::create_symlink("round2.dat", here / "round1.dat", ec);
  fs::create_symlink("round1.dat", here / "round2.dat", ec);
  check(!save(here / "round1.dat", two) && fs::is_symlink(here / "round1.dat") && fs::is_symlink(here / "round2.dat"),
        "...and with two that lead to each other");
  fs::create_symlink("kept", here / "folder.dat", ec);
  check(!save(here / "folder.dat", two) && fs::is_symlink(here / "folder.dat"), "...and with one to a folder");

  fs::create_symlink(fs::path("kept") / "plugins.cache", here / "plugins.cache", ec);
  const std::string cachePath = (here / "plugins.cache").string();
  sonore::host::PluginCache cache, again;
  cache.blacklistPath("/plugins/bad.clap");
  check(cache.save(cachePath.c_str()) && fs::is_symlink(here / "plugins.cache") &&
            fs::is_regular_file(kept / "plugins.cache") && again.load(cachePath.c_str()) &&
            again.isBlacklisted("/plugins/bad.clap"),
        "a plugin cache is written through its link too");
}

static void testPluginCache(const std::string& library) {
  std::printf("\n-- plugin cache --\n");
  namespace fs = std::filesystem;
  using namespace sonore::host;

  const fs::path dir = fs::path(sonoretest::tempDir()) / "cache-folder";
  std::error_code ec;
  fs::create_directories(dir / "maker", ec);
  const std::string ext = fs::path(library).extension().string();
  const std::string gain = (dir / ("gain" + ext)).string();
  const std::string other = (dir / ("other" + ext)).string();
  const std::string file = (dir / "cache").string();
  const char* const cachePath = file.c_str();
  char msg[200];
  fs::copy_file(library, gain, fs::copy_options::overwrite_existing, ec);
  const auto fresh = [&] { fs::remove(file, ec); };
  const auto onDisk = [&](const std::string& path) {
    PluginCache read;
    return read.load(cachePath) && read.isBlacklisted(path);
  };

  // A plugin that was fine, and whose update kills the host: what the version
  // before had in it is not to be offered to a session, which loads it.
  {
    fresh();
    PluginCache cache;
    const std::vector<PluginDescription> found = scanFilesCached({gain}, cache, cachePath);
    const PluginDescription saved = found.empty() ? PluginDescription() : found[0];
    cache.save(cachePath);
    cache.blacklistPath(gain);
    check(!found.empty() && cache.plugins().empty() && !findPlugin(cache.plugins(), saved),
          "a file put on the blacklist takes the plugins it had off the list");
    check(cache.forgive(gain) && scanFilesCached({gain}, cache, cachePath).size() == found.size(),
          "forgiven, it is scanned again, though it has not changed");
    // As a version that kept them wrote it: the blacklist first.
    std::ifstream in(file, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    text.insert(text.find('\n') + 1, "BLACKLIST\t" + gain + "\n");
    { std::ofstream(file, std::ios::binary) << text; }
    PluginCache read;
    check(read.load(cachePath) && read.isBlacklisted(gain) && read.plugins().empty(),
          "nor does a file that already has both bring them back");
  }

  // Two hosts, one cache file, both open.
  {
    fresh();
    PluginCache first, second;
    second.save(cachePath);
    first.load(cachePath);
    second.load(cachePath);
    first.blacklistPath(other); // the plugin that killed it, at its next start
    first.save(cachePath);
    second.remember(gain, {});
    second.save(cachePath);
    second.save(cachePath);
    check(onDisk(other), "one host's save keeps what another has blacklisted since");
    scanFilesCached({}, second, cachePath);
    check(second.isBlacklisted(other), "and its next scan does not open that file either");
    second.forgive(other);
    second.save(cachePath);
    check(!onDisk(other), "forgiven there, it is off the list in the file");
    first.save(cachePath);
    check(!onDisk(other), "and stays off it when a host that still has it writes");
    first.blacklistPath(other);
    first.save(cachePath);
    check(onDisk(other), "until one blacklists it again");
    second.load(cachePath);
    second.clear();
    second.save(cachePath);
    check(!onDisk(other), "and clear() forgets the blacklist in the file too");
  }

  // Forgiven in one host while another has the old list open.
  {
    fresh();
    PluginCache asker, other2;
    asker.blacklistPath(gain);
    asker.save(cachePath);
    asker.load(cachePath);
    other2.load(cachePath);
    asker.forgive(gain);
    const size_t listed = scanFilesCached({gain}, asker, cachePath).size();
    scanFilesCached({}, other2, cachePath);
    check(listed > 0 && !onDisk(gain) && !other2.isBlacklisted(gain),
          "a plugin forgiven in one host is forgiven in another that is open");
    check(scanFilesCached({gain}, asker, cachePath).size() == listed && !asker.isBlacklisted(gain),
          "and the first still lists it at its next scan");
    // Its list saved over another cache, which never had the entry.
    const std::string elsewhere = (dir / "elsewhere").string();
    PluginCache().save(elsewhere.c_str());
    asker.blacklistPath(gain);
    asker.save(cachePath);
    asker.save(elsewhere.c_str());
    PluginCache read;
    check(read.load(elsewhere.c_str()) && read.isBlacklisted(gain),
          "a list saved over another cache file goes there whole");
  }

  // A host that died in a plugin leaves its scan mark, and no more. One open
  // all along opened the same plugin at its next scan, and died too.
  {
    const std::string mark = "SCANNING\t" + gain + "\t" + std::to_string(0x7FFFFFF0ul) + "\n"; // no such process
    const auto died = [&] { std::ofstream(file, std::ios::binary | std::ios::app) << mark; };
    fresh();
    PluginCache open;
    open.save(cachePath);
    died();
    check(scanFilesCached({gain}, open, cachePath).empty() && open.isBlacklisted(gain) && onDisk(gain),
          "a host that was open all along does not open what another one has died in");

    // Named by crashedOn() as this one started, and given another chance by
    // the user: clearCrashMark() is the answer to that mark, not to a new one.
    fresh();
    { std::ofstream(file, std::ios::binary) << "SONORE-PLUGIN-CACHE-1\n" << mark; }
    PluginCache asked;
    const bool named = asked.load(cachePath) && asked.crashedOn() == gain;
    asked.clearCrashMark();
    const bool opened = !scanFilesCached({gain}, asked, cachePath).empty();
    PluginCache next;
    check(named && opened && !asked.isBlacklisted(gain) && next.load(cachePath) && next.crashedOn().empty(),
          "one given another chance with clearCrashMark() is opened, and its mark is gone");
    died();
    check(scanFilesCached({gain}, next, cachePath).empty() && next.isBlacklisted(gain),
          "...until a host dies in it again");

    // Forgiven here, and then the end of the host it was forgiven in: the mark
    // is the last word.
    fresh();
    PluginCache asker, open2;
    asker.blacklistPath(gain);
    asker.save(cachePath);
    open2.load(cachePath);
    asker.forgive(gain);
    asker.save(cachePath);
    died();
    open2.save(cachePath);
    check(scanFilesCached({gain}, open2, cachePath).empty() && open2.isBlacklisted(gain) && onDisk(gain),
          "forgiven, and then the end of the host that forgave it, it is blacklisted again");

    // The other host dies while this one is scanning: the first library writes
    // its mark as it is loaded.
    fresh();
    PluginCache scanning;
    scanning.save(cachePath);
    const std::string early = (dir / ("early" + ext)).string();
    fs::copy_file(library, early, fs::copy_options::overwrite_existing, ec);
    setProcessVar("SONORE_LADSPA_TEST_APPEND_TO", cachePath);
    setProcessVar("SONORE_LADSPA_TEST_APPEND", mark.c_str());
    const std::vector<PluginDescription> found = scanFilesCached({early, gain}, scanning, cachePath);
    setProcessVar("SONORE_LADSPA_TEST_APPEND_TO", nullptr);
    check(!found.empty() && found.back().path == early && scanning.isBlacklisted(gain),
          "nor one that died in it since this scan began");
    fs::remove(early, ec);
  }

  // Moved to a folder of its maker's: a session has the old path.
  {
    fresh();
    PluginCache before;
    const std::vector<PluginDescription> found = scanFilesCached({gain}, before, cachePath);
    PluginDescription unplugged;
    unplugged.path = (dir / "gone.clap").string();
    unplugged.format = "CLAP";
    unplugged.id = "gone";
    const std::string moved = (dir / "maker" / ("gain" + ext)).string();
    fs::remove(moved, ec);
    fs::rename(gain, moved, ec);
    PluginCache cache;
    cache.load(cachePath);
    cache.remember(unplugged.path, {unplugged});
    scanFilesCached({moved}, cache, cachePath);
    const PluginDescription* here = found.empty() ? nullptr : findPlugin(cache.plugins(), found[0]);
    check(here && here->path == moved && loadPlugin(*here) != nullptr,
          "a plugin moved to another folder is found where it is now");
    check(findPlugin(cache.plugins(), unplugged) != nullptr, "and one that is only missing stays on the list");
    fs::rename(moved, gain, ec);
  }

  // A plugin that could not start, for a reason that is not in its file.
  {
    fresh();
    const std::string clap = (dir / "refuses.clap").string();
    fs::copy_file(library, clap, fs::copy_options::overwrite_existing, ec);
    const auto scan = [&](const std::string& path) {
      PluginCache cache; // a host started again
      cache.load(cachePath);
      return scanFilesCached({path}, cache, cachePath).size();
    };
    setProcessVar("SONORE_LADSPA_TEST_REFUSE", "1");
    const size_t refused = scan(clap);
    setProcessVar("SONORE_LADSPA_TEST_REFUSE", nullptr);
    const size_t started = scan(clap);
    std::snprintf(msg, sizeof(msg), "a plugin that refused to start (%d found) is asked again by the next scan (%d)",
                  (int) refused, (int) started);
    check(refused == 0 && started == 1, msg);

    // The start of a library: what is there of a half-copied one.
    const std::string half = (dir / ("half" + ext)).string();
    const auto write = [&](const std::string& bytes) {
      fs::remove(half, ec); // a new file each time: macOS remembers the signature of one written over
      std::ofstream(half, std::ios::binary) << bytes;
    };
    std::ifstream in(library, std::ios::binary);
    std::string whole((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    fresh();
    PluginCache cache;
    write(whole.substr(0, 512));
    const size_t none = scanFilesCached({half}, cache, cachePath).size();
    const bool again = !cache.isUpToDate(half);
    write(whole);
    const size_t all = scanFilesCached({half}, cache, cachePath).size();
    check(none == 0 && again && all == 2 && cache.isUpToDate(half), "and so is a library that does not load");
    write(whole.substr(0, 512) + "!");
    check(scanFilesCached({half}, cache, cachePath).empty() && cache.plugins().size() == 2 && !cache.isUpToDate(half),
          "what was found in it before stays on the list until it does");

    // A folder that is named as a plugin and is none. Windows says of it what
    // it says of a file that may not be read.
    const std::string folder = (dir / "folder.clap").string();
    fs::create_directories(folder, ec);
    { std::ofstream(fs::path(folder) / "notes.txt") << "no plugin"; }
    check(scanFilesCached({folder}, cache, cachePath).empty() && cache.isUpToDate(folder),
          "a folder with no plugin in it is not opened again");
    fs::remove(fs::path(folder) / "notes.txt", ec);
    fs::remove(folder, ec);
    fs::remove(half, ec);
    fs::remove(clap, ec);
  }

  // Updated while it is being scanned: the library has another put in its
  // place as it is asked for its plugins.
  {
    fresh();
    const std::string busy = (dir / ("busy" + ext)).string();
    fs::copy_file(library, busy, fs::copy_options::overwrite_existing, ec);
    fs::copy_file(library, busy + ".new", fs::copy_options::overwrite_existing, ec);
    fs::last_write_time(busy + ".new", fs::last_write_time(busy, ec) + std::chrono::hours(1), ec);
    const FileStamp first = stampOf(busy), second = stampOf(busy + ".new");
    PluginCache cache;
    setProcessVar("SONORE_LADSPA_TEST_UPDATE", busy.c_str());
    scanFilesCached({busy}, cache, cachePath);
    setProcessVar("SONORE_LADSPA_TEST_UPDATE", nullptr);
    check(!(first == second) && stampOf(busy) == second && !cache.isUpToDate(busy),
          "a file replaced while it is scanned is scanned again");
    scanFilesCached({busy}, cache, cachePath);
    check(cache.isUpToDate(busy) && cache.plugins().size() == 2, "...once");
    fs::remove(busy, ec);
    fs::remove(busy + ".old", ec);
  }

  // A cache file that is not all there.
  {
    fresh();
    PluginCache cache;
    const std::string empty = (dir / ("empty" + ext)).string();
    { std::ofstream(empty, std::ios::binary) << "no library"; }
    const size_t found = scanFilesCached({gain, empty}, cache, cachePath).size();
    std::ifstream in(file, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    /** Read as `bytes`: the library is known whole, or is scanned again. */
    bool known = false;
    const auto right = [&](const std::string& bytes) {
      { std::ofstream(file, std::ios::binary) << bytes; }
      PluginCache read;
      read.load(cachePath);
      known = read.isUpToDate(gain);
      return !known || (read.plugins().size() == found && read.plugins()[1].name == cache.plugins()[1].name);
    };
    check(found == 2 && right(text) && known, "a cache file that is whole knows its two plugins");
    int hidden = 0;
    for (size_t cut = 0; cut < text.size(); ++cut) hidden += right(text.substr(0, cut)) ? 0 : 1;
    std::snprintf(msg, sizeof(msg), "one cut short anywhere hides none of them (%d of %d cuts do)", hidden,
                  (int) text.size());
    check(hidden == 0, msg);
    bool rescanned = true;
    size_t lines = 0;
    for (size_t at = 0; (at = text.find("PLUGIN\t", at)) != std::string::npos; ++at, ++lines) {
      std::string without = text;
      without.erase(at, text.find('\n', at) + 1 - at);
      rescanned = rescanned && right(without) && !known;
    }
    check(lines == 2 && rescanned, "nor does one with a plugin's line taken out");

    // As a version that did not count them wrote it: the stamps first.
    const FileStamp gainStamp = stampOf(gain), emptyStamp = stampOf(empty);
    const auto stampLine = [](const std::string& path, const FileStamp& s) {
      return "STAMP\t" + path + "\t" + std::to_string(s.size) + "\t" + std::to_string(s.modified) + "\n";
    };
    const size_t plugins = text.find("PLUGIN\t"), stamps = text.find("STAMP\t");
    const size_t length = stamps > plugins ? stamps - plugins : std::string::npos;
    const std::string older = "SONORE-PLUGIN-CACHE-1\n" + stampLine(gain, gainStamp) + stampLine(empty, emptyStamp) +
                              text.substr((std::min)(plugins, text.size()), length);
    const bool whole = right(older) && known;
    PluginCache read;
    read.load(cachePath);
    check(whole && read.isUpToDate(empty) && read.plugins().size() == 2,
          "one from before the plugins were counted still says what was scanned");
    fs::remove(empty, ec);
  }

  // A bundle, named as a shell completes it.
  {
    const std::string bundle = (dir / "one.lv2").string();
    fs::create_directories(bundle, ec);
    { std::ofstream(fs::path(bundle) / "manifest.ttl", std::ios::binary) << "# not looked in\n"; }
    PluginDescription d;
    d.path = bundle; // as describeFile() gives it
    d.format = "LV2";
    d.id = "urn:one";
    PluginCache cache;
    cache.remember(bundle + "/", {d});
    check(scanFilesCached({bundle + "/"}, cache, nullptr).size() == 1 &&
              scanFilesCached({bundle}, cache, nullptr).size() == 1,
          "a bundle with a slash after its name is known by the next scan, and is the one without");
    cache.remember(bundle + "/", {d});
    check(cache.plugins().size() == 1, "and is listed once however often it is scanned");
    cache.blacklistPath(bundle + "/");
    check(cache.isBlacklisted(bundle) && cache.forgive(bundle) && !cache.isBlacklisted(bundle + "/"),
          "and is on the blacklist, and off it, under either name");
    { std::ofstream(file, std::ios::binary) << "SONORE-PLUGIN-CACHE-1\nBLACKLIST\t" << bundle << "/\n"; }
    PluginCache read;
    check(read.load(cachePath) && read.isBlacklisted(bundle) && read.isBlacklisted(bundle + "/"),
          "and so is one a file has with the slash");
    const std::string tabbed = "/plugins/evil\tname.so";
    { std::ofstream(file, std::ios::binary) << "SONORE-PLUGIN-CACHE-1\nBLACKLIST\t/plugins/evil name.so\n"; }
    read.load(cachePath);
    check(read.isBlacklisted(tabbed) && read.forgive(tabbed) && !read.isBlacklisted(tabbed),
          "a file with a tab in its name is forgiven by that name");
  }
}

/** What this program is when testTwoHosts() starts it: another host, that scans
 *  with the same cache for as long as the file `until` is there. */
static int scanAsAnotherHost(const char* cachePath, const char* until) {
  sonore::host::PluginCache cache;
  cache.load(cachePath);
  // A long list, which takes a moment to write where the disk takes none.
  for (int i = 0; i < 2500; ++i) cache.remember("/plugins/of/a/large/collection/" + std::to_string(i) + ".clap", {});
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  for (int i = 0; std::filesystem::exists(until) && std::chrono::steady_clock::now() < deadline; ++i) {
    sonore::host::scanFilesCached({"/plugins/scanned" + std::to_string(i % 5) + ".clap"}, cache, cachePath);
    std::printf("s");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return 0;
}

/** And one that holds the lock of the cache and gets no further. */
static int holdTheLock(const char* cachePath) {
  const sonore::detail::FileLock lock(std::string(cachePath) + ".lock", 0);
  std::printf(lock.isLocked() ? "h" : "n");
  std::fflush(stdout);
  std::this_thread::sleep_for(std::chrono::seconds(60));
  return 0;
}

static void testTwoHosts() {
  std::printf("\n-- two hosts that write one plugin cache at once --\n");
  namespace fs = std::filesystem;
  using namespace sonore::host;
  const std::string file = (fs::path(sonoretest::tempDir()) / "shared-cache").string();
  const std::string until = file + ".scanning";
  const char* const cachePath = file.c_str();
  const std::string self = currentExecutablePath();
  const auto path = [](int i) { return "/plugins/bad" + std::to_string(i) + ".clap"; };
  const int kPaths = 25;
  const auto onDisk = [&] {
    PluginCache read;
    read.load(cachePath);
    int n = 0;
    for (int i = 0; i < kPaths; ++i) n += read.isBlacklisted(path(i));
    return n;
  };

  PluginCache cache;
  cache.save(cachePath);
  cache.load(cachePath);
  { std::ofstream(until) << "yes"; }
  ChildProcess other;
  char said = 0;
  const bool scans = other.start({self, "--scan-with", file, until}, ChildProcess::wantStdOut) && other.readProcessOutput(&said, 1) == 1;
  int kept = 0;
  for (int i = 0; i < kPaths; ++i) {
    cache.blacklistPath(path(i));
    cache.save(cachePath);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
  }
  scanFilesCached({}, cache, cachePath);
  const int listed = onDisk();
  for (int i = 0; i < kPaths; ++i) kept += cache.isBlacklisted(path(i));
  std::printf("  ---- %d of %d in the file, %d on the list ----\n", listed, kPaths, kept);
  check(scans && listed == kPaths && kept == kPaths, "what one blacklists while the other scans stays on the list");
  for (int i = 0; i < kPaths; ++i) {
    cache.forgive(path(i));
    cache.save(cachePath);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
  }
  std::error_code ec;
  fs::remove(until, ec);
  check(other.waitForProcessToFinish(20000) && onDisk() == 0, "and what it forgives stays off it");

  // The lock is let go of with the process that had it, however that ends.
  ChildProcess stopped;
  bool held = stopped.start({self, "--hold-lock", file}, ChildProcess::wantStdOut) && stopped.readProcessOutput(&said, 1) == 1 && said == 'h';
  stopped.kill();
  stopped.waitForProcessToFinish(20000);
  check(held && sonore::detail::FileLock(file + ".lock", 0).isLocked(),
        "a host that is killed while it writes holds up no other");
  // One that is stuck with it is waited for once, and not for every plugin.
  {
    const sonore::detail::FileLock stuck(file + ".lock", 0);
    std::vector<std::string> many;
    for (int i = 0; i < 20; ++i) many.push_back("/plugins/new" + std::to_string(i) + ".clap");
    const auto start = std::chrono::steady_clock::now();
    scanFilesCached(many, cache, cachePath);
    const std::chrono::duration<double> took = std::chrono::steady_clock::now() - start;
    check(stuck.isLocked() && took.count() < 20.0, "and one that is stuck there holds up a scan once, for a moment");
    // Saved without the lock, and then written over by one that had read the
    // file before that.
    std::string before;
    {
      std::ifstream in(file, std::ios::binary);
      before.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    cache.blacklistPath(path(0));
    const bool saved = cache.save(cachePath) && onDisk() == 1;
    { std::ofstream(file, std::ios::binary) << before; }
    scanFilesCached({}, cache, cachePath);
    check(saved && cache.isBlacklisted(path(0)) && onDisk() == 1,
          "nor does what is blacklisted meanwhile come off the list when another writes over it");
  }
  check(fs::exists(file + ".lock") && !sonore::host::detail::isPluginFileName(file + ".lock") &&
            !LADSPAPluginFormat::fileMightContainThisPluginType(file + ".lock"),
        "the lock's file is none that a scan of its folder would open");
}

int main(int argc, char** argv) {
  if (argc == 4 && std::string(argv[1]) == "--scan-with") return scanAsAnotherHost(argv[2], argv[3]);
  if (argc == 3 && std::string(argv[1]) == "--hold-lock") return holdTheLock(argv[2]);
  std::printf("plugin_state_test\n");
  testValueTreeState();
  testStateBagLarge();
  testMeters();
  testLoadedStateWins();
  testHostsControls();
  testPanelSwappedByItsControl();
  testControlGivenAnother();
  testIntervalSliders();
  testHostType();
  testSavedThroughLinks();
  if (argc < 2) {
    check(false, "no LADSPA test library given: plugin_state_test <ladspa_gain_plugin library>");
  } else {
    testLadspa(argv[1]);
    testPluginList(argv[1]);
    testPluginCache(argv[1]);
    testTwoHosts();
  }
  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  std::printf(g_failures == 0 ? "PLUGIN STATE TESTS PASSED\n" : "PLUGIN STATE TESTS FAILED\n");
  return g_failures == 0 ? 0 : 1;
}
