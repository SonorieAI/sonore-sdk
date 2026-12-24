// SPDX-License-Identifier: Apache-2.0
// An Audio Unit's own editor, as its host hears it. The unit is registered in
// this process and opened through Apple's AudioComponent calls, and what the
// editors do is listened for with an AUEventListener, which is how a host
// writes automation and undo steps. macOS only.
#include <sonore/dsp.h>
#include <sonore/plugin.h>

#include <cmath>
#include <cstdio>
#include <vector>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
};

#define SONORE_NUM_PARAMS 2
static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
    {"tone", "Tone", "", 0.0f, 1.0f, 0.5f, 0},
};
static const sonore::PluginDescriptor kDesc = {
    "com.sonorie.test.auedits", "AU Edits", "Sonorie", "1.0.0",
    "An Audio Unit whose editors are listened to.", "https://sonorie.com", false, kParamTable, SONORE_NUM_PARAMS,
};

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

  // Undone in the host before the unit renders again. The edit still waiting
  // for the audio thread went over what the host had set.
  AudioUnitSetParameter(handle, 0, kAudioUnitScope_Global, 0, 0.0f, 0);
  au::drainUiEvents(unit);
  check(valueOf(0) == 0.0f, "an edit the host undoes while stopped stays undone at the next block");

  AUListenerDispose(listener);
  AudioComponentInstanceDispose(handle);
  std::printf(g_failures ? "AU EDITS TEST FAILED\n" : "AU EDITS TEST PASSED\n");
  return g_failures ? 1 : 0;
}
