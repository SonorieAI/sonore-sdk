// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the Audio Unit editor.
//
// auval validates the unit and does not instantiate its CocoaUI.
// tests/mac_editor_test.cpp does, on a Mac: a native editor and a page, in a
// window, drawn, turned, resized, closed and opened again.
//
// An AU host asks for `kAudioUnitProperty_CocoaUI`, gets the NAME of an
// Objective-C class, instantiates it, and calls `uiViewForAudioUnit:withSize:`
// expecting an NSView back. There is no such class in any framework, so one is
// REGISTERED AT RUNTIME here, the same technique webview_cocoa.h uses for its
// script-message handler, and the reason this SDK needs no .mm file anywhere.
//
// The view it returns is the same WKWebView every other format shows, wired to
// the same `window.sonore` bridge.
#pragma once

#if !defined(__APPLE__) && !defined(SONORE_APPLE_SYNTAX_CHECK)
#error "au_view.h is macOS only"
#endif

#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>

#include "au_wrapper.h"
#include "gui.h"
#include "webview_cocoa.h"

namespace sonore {
namespace au {

/** The Unit behind a host's AudioUnit handle. The handle is an OPAQUE wrapper
 *  owned by the AudioComponent framework. Casting it (an earlier version did)
 *  dereferences framework internals and crashes. The sanctioned route from a
 *  Cocoa view back to its instance is a property read, which the framework
 *  routes to our own getProperty. */
inline Unit* unitFromAudioUnit(void* audioUnit) {
  if (!audioUnit) return nullptr;
  Unit* unit = nullptr;
  UInt32 size = sizeof(unit);
  if (AudioUnitGetProperty((AudioUnit) audioUnit, kSonorePropertyUnitPointer,
                           kAudioUnitScope_Global, 0, &unit, &size) != noErr)
    return nullptr;
  return unit;
}

/** [main-thread] One parameter of this unit, as its host knows it: by the
 *  HOST's handle, never our pointer. */
inline AudioUnitParameter hostParameter(Unit* unit, int index) {
  AudioUnitParameter p{};
  p.mAudioUnit = unit->hostInstance;
  p.mParameterID = (AudioUnitParameterID) index;
  p.mScope = kAudioUnitScope_Global;
  p.mElement = 0;
  return p;
}

/** [main-thread] The user set `index` to `plain`. AU's equivalent of VST3's
 *  IComponentHandler is AUParameterSet, which both applies the value and
 *  posts the notification hosts listen to for automation and undo. Sending
 *  only the queue message would move the sound without the host ever
 *  knowing. */
inline void tellHostValue(Unit* unit, int index, float plain) {
  const AudioUnitParameter p = hostParameter(unit, index);
  AUParameterSet(nullptr, nullptr, &p, plain, 0);
}

/** [main-thread] The user took hold of `index`, or let it go: what a host
 *  writes touch automation by, and folds a drag into one undo step with. AU
 *  spells it as an event rather than a parameter call. */
inline void tellHostGesture(Unit* unit, int index, bool begin) {
  AudioUnitEvent event{};
  event.mEventType = begin ? kAudioUnitEvent_BeginParameterChangeGesture
                           : kAudioUnitEvent_EndParameterChangeGesture;
  event.mArgument.mParameter = hostParameter(unit, index);
  AUEventListenerNotify(nullptr, nullptr, &event);
}

/** The native editor's host: every edit to the AU host as well as the DSP.
 *  The shared one only queues, which is the whole job in CLAP; here a knob on
 *  the native editor moved the sound and recorded no automation, made no undo
 *  step and never marked the project changed. */
inline gfx::EditorHost makeAuEditorHost(Unit* unit) {
  gfx::EditorHost host = clapwrap::makeEditorHost(&unit->shared);
  host.setParameter = [unit, set = host.setParameter](int index, float plain) {
    set(index, plain);
    if (index < SONORE_NUM_PARAMS && uiMayWrite(kDesc, index))
      tellHostValue(unit, index, clampToRange(kDesc.params[index], plain));
  };
  host.beginGesture = [unit, begin = host.beginGesture](int index) {
    begin(index);
    if (index < SONORE_NUM_PARAMS && uiMayWrite(kDesc, index)) tellHostGesture(unit, index, true);
  };
  host.endGesture = [unit, end = host.endGesture](int index) {
    end(index);
    if (index < SONORE_NUM_PARAMS && uiMayWrite(kDesc, index)) tellHostGesture(unit, index, false);
  };
  return host;
}

/** A message from the page, on the main thread. */
inline void viewOnMessage(Unit* unit, const BridgeMessage& message) {
  if (!unit) return;

  // Nothing an interface may not write: out of range, or a parameter the
  // plugin REPORTS (readOnly). See uiMayWrite.
  if ((message.kind == BridgeMessage::Kind::Set || message.kind == BridgeMessage::Kind::GestureBegin ||
       message.kind == BridgeMessage::Kind::GestureEnd) &&
      !uiMayWrite(kDesc, message.index))
    return;
  UiEventQueue::Event e;
  switch (message.kind) {
    case BridgeMessage::Kind::Ready:
      clapwrap::pageReady(&unit->shared);
      return;
    case BridgeMessage::Kind::Activate:
      clapwrap::activateFromPage(&unit->shared, message.text);
      return;
    case BridgeMessage::Kind::Spectrum:
      clapwrap::pageWantsSpectrum(&unit->shared, message);
      return;
    case BridgeMessage::Kind::UserPreset:
      clapwrap::userPresetFromPage(&unit->shared, message);
      return;
    case BridgeMessage::Kind::CaptureKeys:
      // Whose the keyboard is: with it, Command-C and -V are the text field's
      // (performPageShortcut) and not the host's menu's.
      unit->shared.webview.captureKeys = message.value >= 0.5;
      return;
    case BridgeMessage::Kind::Set: {
      if (message.index < 0 || message.index >= SONORE_NUM_PARAMS) return;
      const float plain = clampToRange(kDesc.params[message.index], (float) message.value);
      e.kind = UiEventQueue::Event::Kind::ParamSet;
      e.index = message.index;
      e.value = plain;
      unit->shared.params[message.index] = plain;
      unit->shared.uiEcho[message.index] = plain;
      tellHostValue(unit, message.index, plain);
      break;
    }
    case BridgeMessage::Kind::GestureBegin:
    case BridgeMessage::Kind::GestureEnd: {
      if (message.index >= SONORE_NUM_PARAMS) return;
      tellHostGesture(unit, message.index, message.kind == BridgeMessage::Kind::GestureBegin);
      return;
    }
    case BridgeMessage::Kind::LoadPreset:
      // Through the state path, as the native editor's preset bar loads one:
      // the whole set in one step, so a block runs on all of the preset or
      // none of it, and the host told it was a LOAD (announceOwnStateLoad)
      // and which preset is the present one (announcePresetSelected). This
      // set every parameter through the host instead, one edit each, and the
      // host's own preset menu stayed on the preset before.
      clapwrap::loadPresetByIndex(&unit->shared, message.index);
      return;
    case BridgeMessage::Kind::ChooseFile: {
      std::string path;
      if (!clapwrap::fileForPage(unit->shared, message, &path)) return;
      clapwrap::sendFile(unit->shared.dsp, message.purpose.c_str(), path.c_str());
      unit->shared.uiStateDirty = true;
      // It moved no parameter, so the host is told that there is something to
      // save. An answer of no path is somebody who changed their mind.
      if (!path.empty()) {
        unit->stateDirtyPending.store(true, std::memory_order_release);
        notifyHostOfChanges(unit);
      }
      unit->shared.webview.eval(fileAnswerScript(message.purpose, path));
      return;
    }
    case BridgeMessage::Kind::ContextMenu: {
      // AudioUnit has no way for a plugin to ask its host for a menu. CLAP has
      // an extension and VST3 has IComponentHandler3; AU v2 simply never grew
      // one, so a right-click here does nothing rather than doing something
      // invented. Saying so in a case of its own instead of letting it fall
      // through the default, which would read as an oversight.
      return;
    }
    case BridgeMessage::Kind::NoteOn:
      if (message.note < 0 || message.note > 127) return;
      e.kind = UiEventQueue::Event::Kind::NoteOn;
      e.index = message.note;
      e.value =
          (float) (message.velocity < 1 ? 1 : (message.velocity > 127 ? 127 : message.velocity));
      break;
    case BridgeMessage::Kind::NoteOff:
      if (message.note < 0 || message.note > 127) return;
      e.kind = UiEventQueue::Event::Kind::NoteOff;
      e.index = message.note;
      break;
    case BridgeMessage::Kind::Midi:
      if (!midiEvent(message, &e)) return;
      break;
    default:
      return;
  }
  unit->shared.uiEvents.push(e);
}

/**
 * [main-thread] What size the editor is, kept for the session and for the next
 * view. Nothing tells an AU its view was resized, so its clock looks. Only in
 * a window: a view the host has let go still ticks, and would put its old size
 * over that of a session loaded since.
 */
inline void keepViewSize(Unit* unit) {
  id editor = (id) (unit->shared.guiIsNative ? unit->shared.nativeEditor.handle() : unit->shared.webview.handle());
  if (!editor || !cocoa::msg<id>(editor, sel_registerName("window"))) return;
  const cocoa::CGSizeStruct now =
      gfx::cocoa::msgRect<cocoa::CGRectStruct>(editor, sel_registerName("frame")).size;
  if (!(now.width >= 1.0) || !(now.height >= 1.0)) return;
  const auto width = (uint32_t) (now.width + 0.5), height = (uint32_t) (now.height + 0.5);
  if (width != unit->shared.guiWidth) unit->shared.guiWidth = width;
  if (height != unit->shared.guiHeight) unit->shared.guiHeight = height;
}

/** The ~30 Hz editor clock: push what the page does not know yet. */
inline void viewTick(Unit* unit) {
  if (!unit) return;
  keepViewSize(unit);
  // The main thread's clock, which AU otherwise never gives a plugin: what
  // render recorded for the host is delivered here.
  notifyHostOfChanges(unit);
  if (unit->shared.guiIsNative) {
    unit->shared.nativeEditor.tick();
    return;
  }
  if (!unit->shared.webview.ready()) return;
  unit->shared.webview.eval(clapwrap::uiTickScript(unit->shared));
}

/**
 * [main-thread] The user dragged the native editor's corner. AU has no call to
 * ask its host by: a view that wants another size takes it, and the host, which
 * watches the frame of the view it was given, fits its window round it. The
 * editor fills that view, so it follows.
 *
 * The view is found from the editor's own, not kept: the host owns it and may
 * have let it go.
 */
inline void requestViewResize(Unit* unit, int width, int height) {
  id editor = (id) unit->shared.nativeEditor.handle();
  id container = editor ? cocoa::msg<id>(editor, sel_registerName("superview")) : nullptr;
  if (!container) return;
  uint32_t w = width > 0 ? (uint32_t) width : 1u;
  uint32_t h = height > 0 ? (uint32_t) height : 1u;
  clapwrap::clampEditorSize(&w, &h);
  const cocoa::CGSizeStruct size{(double) w, (double) h};
  using SetSize = void (*)(id, SEL, cocoa::CGSizeStruct);
  reinterpret_cast<SetSize>(objc_msgSend)(container, sel_registerName("setFrameSize:"), size);
}

/** `uiViewForAudioUnit:withSize:`, the one method AUCocoaUIBase requires. */
inline id viewForAudioUnit(id /*self*/, SEL, void* audioUnit, cocoa::CGSizeStruct /*size*/) {
  Unit* unit = unitFromAudioUnit(audioUnit);
  if (!unit) return nullptr;

  // The size the user left it at, or the designed one. Not `size`: that is
  // what a host "prefers", and one with no idea says a stock size to every
  // plugin, commonly 400 by 300, which larger editors were squeezed into.
  uint32_t width = unit->shared.guiWidth, height = unit->shared.guiHeight;
  // Through the SAME function as every other format. This was the one size
  // path that did not go through it, so a plugin declaring a minimum was
  // honoured everywhere except here -- the class of inconsistency the shared
  // clamp exists to prevent, quietly reintroduced by a format added later.
  clapwrap::clampEditorSize(&width, &height);

  // A plain NSView to host the webview, which the AU host then owns.
  // Autoreleased, as AUCocoaUIView.h has it: a host retains the view it gets
  // and releases that. Given away with a count of its own, every one outlived
  // the window it was shown in.
  id container = cocoa::msg<id>(cocoa::cls("NSView"), sel_registerName("alloc"));
  const cocoa::CGRectStruct frame{{0.0, 0.0}, {(double) width, (double) height}};
  using InitFrame = id (*)(id, SEL, cocoa::CGRectStruct);
  container = reinterpret_cast<InitFrame>(objc_msgSend)(
      container, sel_registerName("initWithFrame:"), frame);
  if (!container) return nullptr;
  cocoa::msg<id>(container, sel_registerName("autorelease"));

  clapwrap::editorOpening();
  unit->shared.uiEchoValid = false;

  // A host asks for a NEW view each time it opens the editor and releases it
  // when the window closes, and nothing tells the unit the view went. So the
  // editor the last view held is taken down here, as CLAP's guiDestroy takes
  // it down. It was left up: create() found the old page still there and
  // returned true without putting anything in this container, so every
  // editor after the first opened as an empty view, while the old page went
  // on ticking, detached, until the unit closed.
  unit->shared.nativeEditor.close();
  unit->shared.webview.destroy();

  // The same choice CLAP and VST3 make, from the same function.
  const EditorChoice choice = clapwrap::editorChoice();
  unit->shared.guiIsNative = choice.backend == EditorBackend::Native;
  if (unit->shared.guiIsNative) {
    unit->shared.nativeEditor.setResizeLimits(kDesc.editorLimits);
    unit->shared.nativeEditor.onRequestResize = [unit](int w, int h) { requestViewResize(unit, w, h); };
    unit->shared.nativeEditor.setContentFactory(clapwrap::customEditorFactory(unit->shared.dsp));
    // The page's clock delivers these from viewTick(); this editor has its own.
    unit->shared.nativeEditor.onClock = [unit] {
      keepViewSize(unit);
      notifyHostOfChanges(unit);
    };
    if (unit->shared.nativeEditor.open(container, kDesc.params, (int) kDesc.numParams,
                                       makeAuEditorHost(unit), (int) width, (int) height))
      return container;
    unit->shared.guiIsNative = false; // fall through to the page
  }

  unit->shared.webview.onMessage = [unit](const BridgeMessage& m) { viewOnMessage(unit, m); };
  unit->shared.webview.onTick = [unit]() { viewTick(unit); };
  unit->shared.webview.create(container, width, height, clapwrap::uiHtml(),
                              clapwrap::bridgeScriptFor(unit->shared), kDesc.id);
  return container;
}

/** Register the factory class once. The name must match the string returned for
 *  kAudioUnitProperty_CocoaUI, or the host looks up a class that isn't there
 *  and silently shows its generic sliders instead. */
inline Class registerViewFactory() {
  static Class klass = [] {
    const char* name = auViewFactoryClassName(); // the same string the property returns
    if (Class existing = objc_getClass(name)) return existing;
    apple::stayLoaded((const void*) &viewForAudioUnit); // its methods are our code
    Class c = objc_allocateClassPair((Class) cocoa::cls("NSObject"), name, 0);
    if (!c) return (Class) nullptr;
    // Signature: id (id self, SEL _cmd, void* au, NSSize size)
    class_addMethod(c, sel_registerName("uiViewForAudioUnit:withSize:"), (IMP) viewForAudioUnit,
                    "@@:^v{CGSize=dd}");
    // AUCocoaUIBase also asks for an interface version.
    class_addMethod(c, sel_registerName("interfaceVersion"),
                    (IMP) +[](id, SEL) -> unsigned { return 0; }, "I@:");
    // What a host's menu of views calls this one; NSObject's own answer is the
    // class's name and an address.
    class_addMethod(c, sel_registerName("description"),
                    (IMP) +[](id, SEL) -> id {
                      return cocoa::msg<id>(cocoa::cls("NSString"), sel_registerName("stringWithUTF8String:"),
                                            kDesc.name);
                    },
                    "@@:");
    objc_registerClassPair(c);
    return c;
  }();
  return klass;
}

/** Registered from a static initialiser, so the class exists before any host
 *  can ask for it: a lazily-registered class loses the race with a fast host. */
struct ViewFactoryRegistrar {
  ViewFactoryRegistrar() {
    registerViewFactory();
    viewMaker() = [](void* audioUnit, double width, double height) -> void* {
      return (void*) viewForAudioUnit(nullptr, nullptr, audioUnit, cocoa::CGSizeStruct{width, height});
    };
  }
};
static ViewFactoryRegistrar g_sonoreViewFactoryRegistrar;

} // namespace au
} // namespace sonore
