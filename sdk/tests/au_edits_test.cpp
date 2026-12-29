// SPDX-License-Identifier: Apache-2.0
// An Audio Unit's own editor, as its host hears it. The unit is registered in
// this process and opened through Apple's AudioComponent calls, and what the
// editors do is listened for with an AUEventListener, which is how a host
// writes automation and undo steps. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>
#include <sonore/presets.h>

#include <cmath>
#include <cstdio>
#include <vector>

static int g_living = 0, g_loaded = 0, g_loadedByTheDead = 0;

struct SonoreDsp {
  SonoreDsp() { ++g_living; }
  ~SonoreDsp() { --g_living; }
  void loadFile(const char*, const char*) { ++(g_living ? g_loaded : g_loadedByTheDead); }
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
};

#define SONORE_NUM_PARAMS 2
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
    {"tone", "Tone", "", 0.0f, 1.0f, 0.5f, 0},
};
static const float kSoft[SONORE_NUM_PARAMS] = {-20.0f, 0.25f};
static const sonore::Preset kPresetTable[] = {{"Soft", kSoft, SONORE_NUM_PARAMS}};
static sonore::PluginDescriptor describe() {
  sonore::PluginDescriptor d;
  d.id = "com.sonorie.test.auedits";
  d.name = "AU Edits";
  d.vendor = "Sonorie";
  d.params = kParamTable;
  d.numParams = SONORE_NUM_PARAMS;
  d.presets = kPresetTable;
  d.numPresets = 1;
  d.editor = sonore::EditorKind::Native;
  d.editorLimits.minWidth = 400;
  d.editorLimits.minHeight = 300;
  d.editorLimits.maxWidth = 900;
  d.editorLimits.maxHeight = 700;
  return d;
}
static const sonore::PluginDescriptor kDesc = describe();

#include <sonore/clap_wrapper.h>
#include <sonore/au_wrapper.h>
#include <sonore/au_view.h>

namespace {
int g_failures = 0;
void check(bool ok, const char* what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  if (!ok) ++g_failures;
}
struct Heard {
  AudioUnitEventType type;
  AudioUnitParameterID id;
  float value;
};
std::vector<Heard> g_heard;
void onEvent(void*, void*, const AudioUnitEvent* event, UInt64, AudioUnitParameterValue value) {
  g_heard.push_back({event->mEventType, event->mArgument.mParameter.mParameterID, value});
}
void letItArrive() {
  for (int i = 0; i < 10; ++i) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.02, false);
}
/** Taken, moved to `value`, let go, in that order, and nothing else. */
bool heardDrag(AudioUnitParameterID id, float value) {
  letItArrive();
  bool begun = false, moved = false, ended = false, clean = true;
  for (const Heard& h : g_heard) {
    if (h.id != id) clean = false;
    else if (h.type == kAudioUnitEvent_BeginParameterChangeGesture) begun = !moved && !ended;
    else if (h.type == kAudioUnitEvent_ParameterValueChange) moved = begun && !ended && std::fabs(h.value - value) < 1e-4f;
    else if (h.type == kAudioUnitEvent_EndParameterChangeGesture) ended = moved;
  }
  std::printf("  ---- %zu event(s): taken %d, moved %d, let go %d ----\n", g_heard.size(), begun, moved, ended);
  g_heard.clear();
  return begun && moved && ended && clean;
}
AudioUnit g_unit = nullptr;
int g_presetTold = 0;
void onPreset(void*, AudioUnit, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement) { ++g_presetTold; }
} // namespace

int main() {
  using namespace sonore;
  std::printf("An Audio Unit's editors, as the host hears them\n");
  AudioComponentDescription desc{};
  desc.componentType = kAudioUnitType_Effect;
  desc.componentSubType = 'AuEd';
  desc.componentManufacturer = 'SnrT';
  AudioComponent component =
      AudioComponentRegister(&desc, CFSTR("Sonorie: AU Edits"), 0x10000, (AudioComponentFactoryFunction) SonoreAUFactory);
  AudioUnit handle = nullptr;
  if (!component || AudioComponentInstanceNew(component, &handle) != noErr) {
    check(false, "the unit opens");
    return 1;
  }
  au::Unit* unit = au::unitFromAudioUnit(handle);
  check(unit != nullptr, "the unit opens, and its view can find it");
  if (!unit) return 1;

  AUEventListenerRef listener = nullptr;
  AUEventListenerCreate(&onEvent, nullptr, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode, 0.0f, 0.0f, &listener);
  for (int i = 0; i < SONORE_NUM_PARAMS; ++i)
    for (AudioUnitEventType type : {kAudioUnitEvent_ParameterValueChange, kAudioUnitEvent_BeginParameterChangeGesture,
                                    kAudioUnitEvent_EndParameterChangeGesture}) {
      AudioUnitEvent event{};
      event.mEventType = type;
      event.mArgument.mParameter = {handle, (AudioUnitParameterID) i, kAudioUnitScope_Global, 0};
      AUEventListenerAddEventType(listener, nullptr, &event);
    }
  letItArrive();
  g_heard.clear();

  auto valueOf = [&](AudioUnitParameterID id) {
    AudioUnitParameterValue v = -999.0f;
    AudioUnitGetParameter(handle, id, kAudioUnitScope_Global, 0, &v);
    return (float) v;
  };

  // The native editor.
  const gfx::EditorHost host = au::makeAuEditorHost(unit);
  host.beginGesture(1);
  host.setParameter(1, 0.75f);
  host.endGesture(1);
  check(heardDrag(1, 0.75f), "a knob dragged on the native editor: the host hears it taken, moved and let go");
  check(valueOf(1) == 0.75f, "...and reads its value");

  // The page.
  BridgeMessage m;
  m.index = 0;
  m.kind = BridgeMessage::Kind::GestureBegin;
  au::viewOnMessage(unit, m);
  m.kind = BridgeMessage::Kind::Set;
  m.value = -12.0;
  au::viewOnMessage(unit, m);
  m.kind = BridgeMessage::Kind::GestureEnd;
  au::viewOnMessage(unit, m);
  check(heardDrag(0, -12.0f), "a knob dragged on the page is heard the same way");
  check(valueOf(0) == -12.0f, "...and reads its value");

  // Whose the keyboard is. Dropped, Command-V in a preset's name was the
  // host's Paste, into the project.
  BridgeMessage keys;
  keys.kind = BridgeMessage::Kind::CaptureKeys;
  keys.value = 1.0;
  au::viewOnMessage(unit, keys);
  const bool pages = unit->shared.webview.captureKeys;
  keys.value = 0.0;
  au::viewOnMessage(unit, keys);
  check(pages && !unit->shared.webview.captureKeys, "a page with a text field focused has the keyboard, and gives it back");

  // Undone in the host before the unit renders again. The edit still waiting
  // for the audio thread went over what the host had set.
  AudioUnitSetParameter(handle, 0, kAudioUnitScope_Global, 0, 0.0f, 0);
  au::drainUiEvents(unit);
  check(valueOf(0) == 0.0f, "an edit the host undoes while stopped stays undone at the next block");

  // A factory preset chosen on the page.
  AudioUnitAddPropertyListener(handle, kAudioUnitProperty_PresentPreset, &onPreset, nullptr);
  g_heard.clear();
  BridgeMessage pick;
  pick.kind = BridgeMessage::Kind::LoadPreset;
  pick.index = 0;
  au::viewOnMessage(unit, pick);
  letItArrive();
  check(valueOf(0) == -20.0f && valueOf(1) == 0.25f, "a preset chosen on the page is loaded");
  bool taken = false;
  for (const Heard& h : g_heard) taken = taken || h.type != kAudioUnitEvent_ParameterValueChange;
  std::printf("  ---- %zu event(s) ----\n", g_heard.size());
  check(!g_heard.empty() && !taken, "...the host hears of the new values, and of no knob taken");
  g_heard.clear();
  AUPreset present{};
  UInt32 presentSize = sizeof(present);
  AudioUnitGetProperty(handle, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0, &present, &presentSize);
  check(g_presetTold > 0 && present.presetNumber == 0 && present.presetName &&
            CFStringCompare(present.presetName, CFSTR("Soft"), 0) == kCFCompareEqualTo,
        "...and its preset menu is told which one it is");
  if (present.presetName) CFRelease(present.presetName);
  AudioUnitRemovePropertyListenerWithUserData(handle, kAudioUnitProperty_PresentPreset, &onPreset, nullptr);

  // The editor's corner dragged. The host watches the view it was given, so
  // that view is what has to change size, and the editor with it.
  {
    cocoa::msg<id>(cocoa::cls("NSApplication"), sel_registerName("sharedApplication"));
    id pool = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("NSAutoreleasePool"), sel_registerName("alloc")), sel_registerName("init"));
    id view = au::viewForAudioUnit(nullptr, nullptr, handle, {600.0, 400.0});
    check(view && unit->shared.nativeEditor.isOpen(), "the native editor opens in a view for the host");
    const auto sizeIs = [](id of, double w, double h) {
      const auto f = gfx::cocoa::msgRect<gfx::cocoa::CGRect2>(of, sel_registerName("frame"));
      std::printf("  ---- %.0f x %.0f ----\n", f.size.width, f.size.height);
      return f.size.width == w && f.size.height == h;
    };
    const auto drag = [&](int w, int h) {
      if (unit->shared.nativeEditor.onRequestResize) unit->shared.nativeEditor.onRequestResize(w, h);
    };
    id editor = (id) unit->shared.nativeEditor.handle();
    if (view && editor) {
      check(sizeIs(view, SONORE_UI_WIDTH, SONORE_UI_HEIGHT), "...at its own size, and not the one the host prefers");
      drag(800, 650);
      check(sizeIs(view, 800, 650) && sizeIs(editor, 800, 650), "its corner dragged, the host's view and the editor both follow");
      // The view is not the controls. It grew, and they stayed laid out for
      // the size before: an AU host stretches the view and tells nobody.
      const gfx::GenericEditor* rows = unit->shared.nativeEditor.content();
      std::printf("  ---- the controls are laid out %.0f wide ----\n", rows ? rows->bounds().w : 0.0f);
      check(rows && rows->bounds().w > 760.0f && rows->bounds().w <= 800.0f, "...and its controls are laid out to it");
      drag(5000, 5000);
      check(sizeIs(view, 900, 700) && sizeIs(editor, 900, 700), "...up to the most the plugin allows");
      drag(10, 10);
      check(sizeIs(view, 400, 300) && sizeIs(editor, 400, 300), "...and down to the least");
      cocoa::msg<void>(editor, sel_registerName("removeFromSuperview"));
      drag(800, 650);
      check(sizeIs(view, 400, 300), "...and not once the editor has left that view");
    }
    unit->shared.nativeEditor.close();
    cocoa::msg<void>(pool, sel_registerName("drain"));

    // A host's whole use of a view: retained, shown, let go. Nothing but the
    // host may have it after that.
    int left = 0;
    for (int i = 0; i < 3; ++i) {
      id weak = nullptr;
      pool = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("NSAutoreleasePool"), sel_registerName("alloc")), sel_registerName("init"));
      if (id shown = au::viewForAudioUnit(nullptr, nullptr, handle, {600.0, 400.0})) {
        objc_storeWeak(&weak, shown);
        cocoa::msg<id>(shown, sel_registerName("retain"));
        cocoa::msg<void>(shown, sel_registerName("release"));
      }
      cocoa::msg<void>(pool, sel_registerName("drain"));
      // Counted through a pool of its own: reading a weak reference retains it.
      pool = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("NSAutoreleasePool"), sel_registerName("alloc")), sel_registerName("init"));
      left += objc_loadWeak(&weak) != nullptr;
      cocoa::msg<void>(pool, sel_registerName("drain"));
      objc_storeWeak(&weak, nullptr);
    }
    std::printf("  ---- %d of 3 views left ----\n", left);
    check(left == 0, "a view the host has let go of is gone");
    check(unit->shared.nativeEditor.isOpen(), "...and the editor that was in it is still the unit's to close");
    unit->shared.nativeEditor.close();
  }

  AUListenerDispose(listener);
  // A file for the page, and then one the host closes the unit under.
  BridgeMessage ask;
  ask.kind = BridgeMessage::Kind::ChooseFile;
  ask.purpose = "sample";
  g_unit = handle;
  FileDialog::standIn() = [](const std::string&) { return std::string("/a/kick.wav"); };
  au::viewOnMessage(unit, ask);
  check(g_loaded == 1, "a file chosen for the page reaches the unit");
  FileDialog::standIn() = [](const std::string&) {
    AudioComponentInstanceDispose(g_unit);
    return std::string("/a/kick.wav");
  };
  au::viewOnMessage(unit, ask);
  FileDialog::standIn() = nullptr;
  check(g_living == 0 && g_loaded == 1 && g_loadedByTheDead == 0,
        "closed while the dialog is up, it is handed nothing");
  std::printf(g_failures ? "AU EDITS TEST FAILED\n" : "AU EDITS TEST PASSED\n");
  return g_failures ? 1 : 0;
}
