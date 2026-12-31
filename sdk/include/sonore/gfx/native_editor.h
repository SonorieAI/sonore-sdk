// SPDX-License-Identifier: Apache-2.0
//
// The native editor as a plugin format sees it: one object with a window in
// it, opened into whatever handle the host passes down.
//
// ── What this adds over GenericEditor ───────────────────────────────────────
//
// GenericEditor is a Component. It has no window, no timer and no font, which
// is exactly why it can be tested by rendering into a Bitmap. This file is the
// part that cannot be tested that way: finding a typeface, making a real OS
// window, and keeping the two alive together for as long as the host wants an
// editor open.
//
// Keeping them apart means the untestable part is small and dull. Everything
// with a rule in it -- which curve, which gesture, which pixel -- is on the
// other side of the line.
//
// ── When there is no window backend ─────────────────────────────────────────
//
// Win32, X11 and Cocoa each have one. Where none can run -- no display on
// Linux, an unsupported platform -- isAvailable() says so and
// unavailableReason() says why, so a wrapper can fall back to the webview and
// the fallback names its reason instead of the editor silently being a blank
// rectangle.
//
// On Linux, "available" is decided TWICE: once at compile time, because
// <X11/Xlib.h> may not have been installed when the plugin was built, and once
// at runtime, because libX11.so.6 may not be on the machine that loads it.
// Both are real -- a build container is usually minimal and a Wayland-only
// session genuinely has no Xlib -- and both name themselves differently.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>

#include "../plugin.h"
#include "font.h"
#include "../commands.h"
#include "plugin_editor.h"
#include "popup.h"
#include "preset_bar.h"
#include "tooltip.h"
#include "resizer.h"
#include "viewport.h"
#include "system_font.h"

#if defined(_WIN32)
#include "window_win32.h"
#define SONORE_HAS_NATIVE_WINDOW_BACKEND 1
#endif

#if defined(__ANDROID__)
#include "window_android.h"
#define SONORE_HAS_NATIVE_WINDOW_BACKEND 1
#elif defined(__linux__)
#include "window_x11.h"
#if defined(SONORE_X11_HEADERS)
#define SONORE_HAS_NATIVE_WINDOW_BACKEND 1
#endif
#endif

#if defined(__APPLE__)
#include "../apple_platform.h"
#if defined(SONORE_IOS)
#include "window_uikit.h"
#else
#include "window_cocoa.h"
#endif
#define SONORE_HAS_NATIVE_WINDOW_BACKEND 1
#endif

#if defined(__ANDROID__) || defined(SONORE_IOS)
#include "animated_position.h"
#endif

namespace sonore {
namespace gfx {

// One alias per platform, chosen once, so the class below is written once. The
// two peers deliberately expose the same surface; a difference between them
// has to be written on purpose rather than arrived at.
#if defined(_WIN32)
/** This platform's window peer: NativeWindow on Windows, NativeWindowCocoa on
 *  macOS, NativeWindowX11 on Linux with the X11 headers. Not declared where
 *  there is no backend. */
using PlatformWindow = NativeWindow;
#elif defined(__APPLE__) && defined(SONORE_IOS)
using PlatformWindow = NativeWindowUIKit;
#elif defined(__APPLE__)
using PlatformWindow = NativeWindowCocoa;
#elif defined(__ANDROID__)
using PlatformWindow = NativeWindowAndroid;
#elif defined(__linux__) && defined(SONORE_X11_HEADERS)
using PlatformWindow = NativeWindowX11;
#endif

namespace detail {
/** The screens as they are now, for whoever is about to place a window by
 *  them: the list was last read when a window opened, and a monitor may have
 *  come or gone since. On Android and iOS a menu is part of what the editor is
 *  in, so that is their one screen: the app's surface, or the window of
 *  `owner`, the editor's handle() -- less what the system draws over it. */
inline void refreshDisplays(void* owner) {
#if defined(__ANDROID__)
  (void) owner;
  const AndroidSurface& surface = AndroidSurface::instance();
  if (surface.width() <= 0 || surface.height() <= 0) return;
  Display screen;
  screen.bounds = Rect(0.0f, 0.0f, (float) surface.width(), (float) surface.height());
  screen.workArea = Rect((float) surface.insetLeft(), (float) surface.insetTop(),
                         (float) surface.contentWidth(), (float) surface.contentHeight());
  screen.scale = surface.densityScale();
  screen.isMain = true;
  Displays::set({screen});
#elif defined(__APPLE__) && defined(SONORE_IOS)
  PlatformWindow::refreshDisplays(owner);
#else
  (void) owner;
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
  PlatformWindow::refreshDisplays();
#endif
#endif
}

/** Where row `row` of the list somebody was shown is in the list there is now:
 *  the same place while nothing has changed, else the item that says the same
 *  -- the second of two that do, if it was the second -- or -1 when that has
 *  gone. */
inline int rowNow(const std::vector<std::string>& shown, int row, const std::vector<std::string>& now) {
  if (row < 0 || (size_t) row >= shown.size()) return -1;
  if (now == shown) return row;
  const std::string& picked = shown[(size_t) row];
  auto before = std::count(shown.begin(), shown.begin() + row, picked);
  for (size_t i = 0; i < now.size(); ++i)
    if (now[i] == picked && before-- == 0) return (int) i;
  return -1;
}
} // namespace detail

/**
 * A popup menu with a window under it.
 *
 * Holds all three things a live menu is -- the item list, the component that
 * draws it, and the window it lives in -- because all three have to die
 * together and at a moment nobody is on the stack of. A menu that outlives its
 * items draws freed strings; a window that outlives its grab locks the desktop.
 *
 * The caller keeps this object alive and calls closeIfDone() from its own tick.
 * There is no modal loop: a plugin runs inside a host's UI thread, and spinning
 * one there is how a plugin freezes a DAW.
 */
class PopupWindow {
public:
  /** Nothing showing until show(). */
  PopupWindow() = default;
  /** Not copyable: the window and the menu's callbacks point at this object. */
  PopupWindow(const PopupWindow&) = delete;
  PopupWindow& operator=(const PopupWindow&) = delete;
  /** Closes the menu if it is up, without calling onChosen. */
  ~PopupWindow() { close(); }

  /** Whether this build has a window backend at all. show() can still fail at
   *  run time. */
  static bool isAvailable() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return true;
#else
    return false;
#endif
  }

  /** The editor the menu belongs to, by its window's handle(), or null. iOS
   *  opens the menu in that editor's window and, without it, in the newest
   *  editor's; elsewhere a menu is a window of the desktop's. A NativeEditor
   *  says so for its popup(). */
  void setOwner(void* handle) { owner_ = handle; }

  /**
   * Show `menu` with its top-left corner placed against the anchor.
   *
   * The anchor is in DESKTOP coordinates and is the control that opened the
   * menu -- its position and height, so the menu can drop below it and flip
   * above when there is no room. `onChosen` is called exactly once, with the
   * item's id or 0 for dismissed.
   */
  bool show(PopupMenu menu, Font font, float anchorX, float anchorY, float anchorHeight,
            float screenW, float screenH, std::function<void(int)> onChosen,
            float scale = 1.0f) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    close();
    if (menu.isEmpty()) return false;

    menu_ = std::move(menu);
    onChosen_ = std::move(onChosen);
    const float w = menu_.preferredWidth(font);
    float h = menu_.preferredHeight();
    // The anchor is in device pixels; so must the size be that it is fitted
    // against the screen with. The window is then opened at the editor's own
    // scale (Windows, X11), so the menu is the size of the control that
    // opened it.
    const float s = scale > 0.0f ? scale : 1.0f;
    // The screen the ANCHOR is on, not the main one. A menu opened near the
    // bottom of a second monitor used to be checked against the first
    // monitor's height, decide it fitted, and be drawn off the bottom of the
    // screen it was actually on.
    (void) screenW;
    (void) screenH;
    detail::refreshDisplays(owner_);
    // One that is taller than the screen is as tall as the screen, and scrolls.
    const float room = std::floor(Displays::containing({anchorX, anchorY}).workArea.h / s);
    if (room > PopupMenu::kItemHeight * 3.0f && h > room) h = room;
    const Point at = PopupMenu::placeOnScreen(anchorX, anchorY, anchorHeight, w * s, h * s);
    const int across = (int) std::ceil(w), down = (int) std::ceil(h);

    content_ = std::unique_ptr<PopupContent>(new PopupContent(menu_, font));
    content_->onDismiss = [this](int id) { finish(id); };
    window_.onDismissedOutside = [this]() { finish(0); };

#if !defined(__APPLE__)
    const bool opened = window_.openPopup(*content_, (int) at.x, (int) at.y, across, down,
                                          /*grabMouse=*/true, s);
#elif defined(SONORE_IOS)
    const bool opened = window_.openPopup(*content_, (int) at.x, (int) at.y, across, down,
                                          /*grabMouse=*/true, /*scale=*/0.0f, owner_);
#else
    const bool opened = window_.openPopup(*content_, (int) at.x, (int) at.y, across, down);
#endif
    if (!opened) {
      content_.reset();
      onChosen_ = nullptr;
      return false;
    }
    open_ = true;
    return true;
#else
    (void) menu; (void) font; (void) anchorX; (void) anchorY; (void) anchorHeight;
    (void) screenW; (void) screenH; (void) onChosen; (void) scale;
    return false;
#endif
  }

  /** From a show() that succeeded until close() -- which, after a choice, the
   *  next tick() does. */
  bool isOpen() const { return open_; }

  /** A key that came to the window the menu was opened from. On Windows and X11
   *  the keyboard stays there, so that the host's does; give the menu the first
   *  look at each, and true means that it was the menu's. */
  bool keyPressed(const KeyPress& key) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    // What it leads to may destroy this, so nothing is looked at afterwards.
    return open_ && !done_ && content_ && content_->keyPressed(key);
#else
    (void) key;
    return false;
#endif
  }

  /** Drain input, and tear the window down once something has been chosen.
   *
   *  Separate from the choice itself on purpose: finish() runs inside the
   *  window procedure, and destroying a window from inside its own message
   *  handler is how a peer ends up painting into a half-freed object. */
  void tick() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    if (!open_) return;
    // Pumping is where the choice is made on X11, and what it leads to may
    // destroy this.
    const std::weak_ptr<char> still = life_;
    pump();
    if (still.expired()) return;
    if (done_) close();
#endif
  }

  /** Take the window down now and drop onChosen without calling it. Safe when
   *  nothing is open. onChosen has no need of it -- tick() closes after a
   *  choice -- but may, or show the next menu, or destroy this object. */
  void close() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    window_.close();
    content_.reset();
    open_ = false;
    done_ = false;
    // The callback is dropped LAST and only here: a caller may well have
    // destroyed whatever it captured by now.
    onChosen_ = nullptr;
#endif
  }

  /** The menu window's platform handle (an HWND, an NSView, an X Window), or
   *  null when none is open. */
  void* handle() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return window_.handle();
#else
    return nullptr;
#endif
  }

  /** The component drawing the menu while it is open, else null. Owned here. */
  PopupContent* content() { return content_.get(); }

private:
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
  void pump() {
#if defined(__linux__) && defined(SONORE_X11_HEADERS)
    window_.processEvents();
#else
    window_.renderIfDirty();
#endif
  }

  /** Called from inside the window's own event handling. Records the answer and
   *  gets out; the window is closed by the next tick. */
  void finish(int id) {
    if (done_) return;
    done_ = true;
    // Last, and out of here first: it may show another menu in this same object.
    const std::function<void(int)> chosen = std::move(onChosen_);
    onChosen_ = nullptr;
    if (chosen) chosen(id);
  }

  PlatformWindow window_;
  std::shared_ptr<char> life_ = std::make_shared<char>();
#endif
  PopupMenu menu_;
  std::unique_ptr<PopupContent> content_;
  std::function<void(int)> onChosen_;
  void* owner_ = nullptr;
  bool open_ = false;
  bool done_ = false;
};

/**
 * A small window that shows a component and takes no input at all.
 *
 * A tooltip is not a menu. A menu grabs the pointer because it has to hear the
 * click that dismisses it; a tooltip that grabbed would stop the user reaching
 * the very control it is describing, and on macOS taking key focus would pull
 * it off the host every time one appeared.
 *
 * So it is the same platform window with the grab turned off, and it exists as
 * a separate class rather than a flag on PopupWindow because the two have
 * nothing else in common -- no dismissal, no choice, no callback.
 */
class TooltipWindow {
public:
  TooltipWindow() = default;
  TooltipWindow(const TooltipWindow&) = delete;
  TooltipWindow& operator=(const TooltipWindow&) = delete;
  /** Closes the window if it is showing. */
  ~TooltipWindow() { close(); }

  /** The editor it belongs to, as PopupWindow::setOwner. */
  void setOwner(void* handle) { owner_ = handle; }

  /**
   * Show `content` in a frameless window at (screenX, screenY) on the desktop,
   * `width` by `height` logical units at `scale`, that takes no mouse and no
   * keyboard. Replaces any tooltip showing. `content` is not owned and must
   * outlive the window or its close().
   *
   * False when a size is 0 or less, the window could not open, or there is no
   * backend.
   */
  bool show(Component& content, int screenX, int screenY, int width, int height,
            float scale = 1.0f) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    close();
    if (width <= 0 || height <= 0) return false;
#if !defined(__APPLE__)
    if (!window_.openPopup(content, screenX, screenY, width, height, /*grabMouse=*/false, scale))
      return false;
#elif defined(SONORE_IOS)
    (void) scale;
    if (!window_.openPopup(content, screenX, screenY, width, height, /*grabMouse=*/false, /*scale=*/0.0f, owner_))
      return false;
#else
    (void) scale;
    if (!window_.openPopup(content, screenX, screenY, width, height, /*grabMouse=*/false))
      return false;
#endif
    open_ = true;
    return true;
#else
    (void) content; (void) screenX; (void) screenY; (void) width; (void) height; (void) scale;
    return false;
#endif
  }

  /** Take the window down; safe when none is showing. */
  void close() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    window_.close();
    open_ = false;
#endif
  }

  /** Whether a show() succeeded and no close() came after. */
  bool isOpen() const { return open_; }

  /** The window's platform handle, or null when none is showing. */
  void* handle() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return window_.handle();
#else
    return nullptr;
#endif
  }

private:
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
  PlatformWindow window_;
#endif
  void* owner_ = nullptr;
  bool open_ = false;
};

/** The strip along a window's bottom edge where an instrument's keyboard
 *  is docked (GenericEditor::dockKeyboard): painted as the editor is, so the
 *  padding around the keys is not whatever the window last held there. */
namespace detail {
class KeyboardDock : public Widget {
public:
  void paint(Graphics& g) override { g.fillAll(lookAndFeel().background()); }
};
} // namespace detail

/**
 * A GenericEditor with a window around it.
 *
 * Owns the content, the attachments and the OS window. Non-copyable by
 * construction: the window procedure holds a pointer to this object.
 */
class NativeEditor {
public:
  /** Closed: open() builds the editor and its window. */
  NativeEditor() = default;
  NativeEditor(const NativeEditor&) = delete;
  NativeEditor& operator=(const NativeEditor&) = delete;
  /** Closes everything open() built. */
  ~NativeEditor() { close(); }

  /**
   * Whether this build, on this machine, can put a native editor on screen.
   *
   * The runtime half matters as much as the compile-time half on Linux: a
   * plugin built against Xlib still has to find libX11.so.6 at load, and a
   * Wayland-only session does not have it. Answering from the build alone
   * would produce an editor that opens into nothing.
   */
  static bool isAvailable() {
#if defined(__linux__) && defined(SONORE_X11_HEADERS)
    return x11::xlib().ok;
#elif defined(__APPLE__) && defined(SONORE_IOS)
    return NativeWindowUIKit::isAvailable();
#elif defined(__APPLE__)
    // Runtime, like X11 and unlike Windows: the peer needs CoreGraphics
    // symbols and an NSView class, and a process without a UI has neither.
    return NativeWindowCocoa::isAvailable();
#elif defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return true;
#else
    return false;
#endif
  }

  /** Never null, and never vague: a caller that degrades has to be able to say
   *  what it degraded away from. */
  static const char* unavailableReason() {
#if defined(__linux__) && defined(SONORE_X11_HEADERS)
    return x11::xlib().ok ? "" : "libX11.so.6 is not on this machine";
#elif defined(__ANDROID__)
    return "";
#elif defined(__linux__)
    return "this plugin was built without the X11 headers, so it has no native window";
#elif defined(__APPLE__) && defined(SONORE_IOS)
    return NativeWindowUIKit::isAvailable() ? "" : "UIKit is not loaded in this process";
#elif defined(__APPLE__)
    return NativeWindowCocoa::isAvailable() ? ""
                                            : "CoreGraphics or AppKit is not loaded in this process";
#elif defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return "";
#else
    return "no native window backend for this platform";
#endif
  }

  /**
   * Build the editor and show it inside `parent`.
   *
   * `params` must outlive this object -- it is the descriptor's own table,
   * which is static in every generated plugin.
   */
  bool open(void* parent, const ParamInfo* params, int numParams, const EditorHost& host,
            int width, int height) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    close();
    // A missing typeface is not a failure to open. Font draws nothing when it
    // has no face, so the controls are all still there and still work; only
    // the labels are gone. A blank window would be the worse answer.
    auto face = systemTypeface();
    Font font = face ? Font(face, 13.0f) : Font();
    hasFont_ = face != nullptr;

    // ── The plugin's own face, when its DSP makes one ─────────────────────
    //
    // It fills the window and lays itself out to whatever size the host
    // gives -- no viewport, because a designed editor is designed for its
    // box, and a scroll bar appearing over it would be a layout bug made to
    // look intentional. Everything else below is shared with the generic
    // editor: the clock, the tooltips, the resize border, the menus.
    if (contentFactory_) custom_ = contentFactory_(host);
    if (custom_) {
      if (!custom_->font().isValid()) custom_->setFont(font);
      custom_->setBounds({0.0f, 0.0f, (float) width, (float) height});
      custom_->onOpenComboMenu = [this](ComboBox& box) { openMenuFor(box); };
      custom_->onNativeWindow = [this]() -> void* { return window_.isOpen() ? window_.handle() : nullptr; };
    } else {
      editor_ = std::unique_ptr<GenericEditor>(new GenericEditor(params, numParams, host, font));

      // The preset bar along the top, when the wrapper has presets to offer:
      // which preset is playing, previous and next, and the menu that saves,
      // renames, deletes, imports and exports (preset_bar.h). The generic
      // editor is what a plugin with no face of its own gets, and a user of
      // one still has sounds to keep.
      const float top = host.presets ? PresetBar::kHeight : 0.0f;
      if (host.presets) {
        presetBar_ = std::unique_ptr<PresetBar>(new PresetBar(host.presets));
        presetBar_->setFont(font);
        presetBar_->setBounds({0.0f, 0.0f, (float) width, top});
      }

      // A plugin with forty parameters makes an editor taller than a screen,
      // and a host given that size clips it or refuses it -- either way the
      // last parameters cannot be reached. The viewport is always there and
      // shows a bar only when there is something to scroll, so a four-knob
      // plugin looks exactly as it did.
      // An instrument's keyboard stays in view along the bottom edge rather
      // than scrolling away under the rows (see dockKeyboard).
      if (MidiKeyboard* keys = editor_->dockKeyboard()) {
        keyboardDock_ = std::unique_ptr<detail::KeyboardDock>(new detail::KeyboardDock());
        keyboardDock_->addChild(keys);
      }
      viewport_ = std::unique_ptr<Viewport>(new Viewport());
      viewport_->setBounds({0.0f, top, (float) width, (float) height - top - dockHeight()});
      editor_->setSize((float) width - ScrollBar::kThickness, editor_->preferredHeight());
      viewport_->setViewedComponent(editor_.get());
#if defined(__ANDROID__) || defined(SONORE_IOS)
      // A finger has no wheel: it scrolls by dragging what it wants moved. Not
      // by a slider, whose drags are its own.
      scroller_ = std::unique_ptr<ViewportDragScroller>(new ViewportDragScroller(*viewport_));
      scroller_->setTicksFromVBlank(false); // the window's clock is one here
      for (int i = 0; i < numParams; ++i) scroller_->setIgnoresDragsFrom(editor_->slider(i));
#endif
      placeDock((float) width, (float) height);
    }

    // ── The root, which used to be the viewport itself ─────────────────────
    //
    // A plain container now, holding the viewport and the resize border above
    // it. The border has to be a SIBLING drawn last rather than a parent: it
    // must be on top to receive the edge, and it must not be in the way of
    // anything else, which is what hitTestPoint gives it.
    //
    // It is a Component and not a Widget on purpose -- it paints nothing, so
    // whatever the editor draws still reaches the window unchanged.
    root_ = std::unique_ptr<Component>(new Component());
    root_->setBounds({0.0f, 0.0f, (float) width, (float) height});
    root_->setAccessibilityIgnored(true);
    if (custom_) root_->addChild(custom_.get());
    else root_->addChild(viewport_.get());
    if (keyboardDock_) root_->addChild(keyboardDock_.get());
    if (presetBar_) root_->addChild(presetBar_.get());

    border_ = std::unique_ptr<ResizableBorder>(new ResizableBorder());
    naturalWidth_ = (float) width;
    naturalHeight_ = (float) height;
    border_->setCurrentSize((float) width, (float) height);
    border_->setBounds({0.0f, 0.0f, (float) width, (float) height});
    applyResizeLimits();
    root_->addChild(border_.get());

    ResizableBorder* border = border_.get();
    border_->onResize = [this, border](float, float, float w, float h) {
      // ASKED FOR, not applied. The host owns the frame: an editor that
      // resized itself would be a window of one size inside a frame of
      // another. If the host agrees it calls back through setSize, and that
      // is the only thing that actually changes anything here.
      border->setCurrentSize(w, h);
      if (onRequestResize) onRequestResize((int) (w + 0.5f), (int) (h + 0.5f));
    };

    // A window resized from outside -- a host stretching its view, an AU's or a
    // standalone's on macOS -- grew the picture and left every control where it
    // was: only setSize laid out, and those hosts do not call it.
    window_.onResized = [this] { layOutContent(); };

    // SUBSCRIBED, not merely available. The window has carried a 33 ms clock
    // since it was written and nothing was listening to it: tick() existed and
    // was only ever called from the webview's callback, which a native editor
    // by definition does not have. The editor therefore never followed
    // automation, a preset load or host undo -- it looked completely correct
    // until something moved a parameter without the mouse.
    //
    // Set BEFORE open(): the Win32 peer starts its timer inside open, and X11
    // fires this from its first processEvents.
    window_.onTick = [this]() {
      // ONE clock for the frame, read once and handed to everything in it.
      //
      // It used to be counted inside updateTooltip, which was the only thing
      // that needed a time -- so when the editor's sections started animating
      // there was no clock to give them, and a second counter would have been
      // a second answer to "what time is it" drifting against the first.
      const double now = nextFrame();
      // What the plugin does in here, or on a choice from the menu, may destroy
      // all of this: a "Close" in a menu, or a host that hears of the change.
      const std::weak_ptr<char> still = life_;

      if (custom_) custom_->editorTick(now);
      if (still.expired()) return;
      if (editor_) {
        editor_->sync();
        // Sections opening and closing. Re-ask the height only when something
        // MOVED: it is the viewport's scroll range, and recomputing it every
        // frame of a still editor would be work for nothing.
        if (editor_->tickAnimations(now) && viewport_) {
          editor_->setSize(editor_->bounds().w, editor_->preferredHeight());
          // Not setViewedComponent, which has nothing to do for the component it
          // already has: the bar stayed when a section closed, and did not come
          // when one opened, with the rows past the edge out of reach.
          viewport_->contentResized();
        }
      }
#if defined(__ANDROID__) || defined(SONORE_IOS)
      if (scroller_ && scroller_->isCoasting())
        scroller_->tick(std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
      if (presetBar_) presetBar_->tick();
      updateTooltip(now);
      // The menu rides the editor's clock rather than one of its own. It is a
      // separate window with separate input, and something has to pump it or a
      // drop-down opens and then ignores the mouse.
      popup_.tick();
      if (still.expired()) return;
      if (onClock) onClock();
    };

    // A stepped parameter drops down a real menu, ticked at the current
    // choice. GenericEditor cannot do this itself: a popup is a top-level
    // window and it is a Component.
    if (editor_) editor_->onOpenComboMenu = [this](ComboBox& box) { openMenuFor(box); };

    // Commands see a key only after the tree has declined it. See the comment
    // on MouseRouter::onUnhandledKey for why that order is the whole point.
    commandsRouterHook_ = [this](const KeyPress& key) { return commands_.keyPressed(key); };

    if (!window_.open(parent, *root_, width, height)) {
      presetBar_.reset();
      root_.reset();
      border_.reset();
#if defined(__ANDROID__) || defined(SONORE_IOS)
      scroller_.reset();
#endif
      viewport_.reset();
      keyboardDock_.reset();
      editor_.reset();
      custom_.reset();
      return false;
    }
    popup_.setOwner(window_.handle());
    tooltipWindow_.setOwner(window_.handle());
    if (MouseRouter* router = window_.router()) {
      router->onUnhandledKey = commandsRouterHook_;
      router->onKeyFirst = [this](const KeyPress& key) { return popup_.keyPressed(key); };
      if (onControlPressed) {
        router->onPressFirst = [this](Component* target) {
          for (const Component* c = target; c; c = c->parent())
            if (c->parameterIndex() >= 0) {
              const std::function<bool(int)> pressed = onControlPressed;
              return pressed(c->parameterIndex());
            }
          return false;
        };
      }
    }
    return true;
#else
    (void) parent; (void) params; (void) numParams; (void) host; (void) width; (void) height;
    return false;
#endif
  }

  /**
   * The plugin's named actions -- undo, save preset, bypass.
   *
   * Register them before open(), or after; the hook is installed either way.
   * A key reaches these only when nothing in the component tree took it.
   */
  CommandManager& commands() { return commands_; }
  /** The same, read-only. */
  const CommandManager& commands() const { return commands_; }

  /** [main-thread] Take the editor down: the menu and the tooltip, then the
   *  window, then the components outside in. Safe when nothing is open, and
   *  open() may be called again after. */
  void close() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    // The menu first of all: it is a separate top-level window holding a
    // pointer grab, and an editor that closed with one still up would leave the
    // desktop unable to click on anything.
    popup_.close();
    tooltipWindow_.close();
    popup_.setOwner(nullptr);
    tooltipWindow_.setOwner(nullptr);
    tooltips_.clear();
    // Then the window: its procedure paints the content, and freeing the
    // content while a WM_PAINT can still arrive is the same bug in the other
    // order.
    window_.close();
    // Outside in, because each of these holds a pointer to the next. The root
    // holds the viewport and the border; the viewport holds the editor. Freeing
    // any of them before the thing that points at it is the same bug the
    // window_.close() above avoids, one level down. The preset bar first of
    // those: its questions may be up in the root.
    presetBar_.reset();
    root_.reset();
    border_.reset();
#if defined(__ANDROID__) || defined(SONORE_IOS)
    scroller_.reset();
#endif
    viewport_.reset();
    // Before the editor, which owns the keyboard this strip holds.
    keyboardDock_.reset();
    editor_.reset();
    custom_.reset();
#endif
  }

  /** Whether open() succeeded and close() has not run since. */
  bool isOpen() const {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return ((editor_ != nullptr && viewport_ != nullptr) || custom_ != nullptr) && window_.isOpen();
#else
    return false;
#endif
  }

  /** Whether text is being drawn. False means every label is blank because no
   *  typeface was found on this machine -- worth saying out loud rather than
   *  leaving a user to wonder. */
  bool hasText() const { return hasFont_; }

  /** The editor's window as the platform knows it -- an HWND, an NSView, an X
   *  Window -- or null when it is not open. */
  void* handle() const {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return window_.handle();
#else
    return nullptr;
#endif
  }

  /** Show or hide the window without closing it, as a host's show and hide ask.
   *  Ignored when not open. */
  void setVisible(bool shouldBeVisible) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    if (isOpen()) window_.setVisible(shouldBeVisible);
#else
    (void) shouldBeVisible;
#endif
  }

  /**
   * `width` and `height` are LOGICAL units.
   *
   * They used to be device pixels, and the caller did the multiplying: the CLAP
   * wrapper computed `logical * scale` and passed the product. Which meant the
   * component tree was laid out to a DEVICE size, so at 200% a 620-point editor
   * became a 1240-unit one drawn at 1240 pixels -- the same controls at the same
   * pixel sizes, which on that display is half their intended physical size.
   * The interface did not scale. It got denser and smaller.
   *
   * The scale is now setScale's business and nobody else's.
   */
  void setSize(int width, int height) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    if (!isOpen()) return;
    window_.setLogicalSize((float) width, (float) height);
    layOutContent();
#else
    (void) width; (void) height;
#endif
  }

  /**
   * What one logical unit is worth on this display.
   *
   * The host's answer -- it may be compositing our view into a surface it
   * scales itself, which is a thing only it can know -- or, from a host that
   * gives none, the scale of the size it was told. Until this is called the
   * editor is drawn at what the peer asked the screen.
   *
   * The window keeps its LOGICAL size across the change, which is the point: the
   * editor stays the same physical size on the desk and gains pixels.
   */
  void setScale(float scale) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    if (!isOpen()) return;
    const float logicalW = window_.logicalWidth();
    const float logicalH = window_.logicalHeight();
    window_.setScale(scale);
    window_.setLogicalSize(logicalW, logicalH);
    layOutContent();
#else
    (void) scale;
#endif
  }

  /** Device pixels per logical unit: the host's, from setScale, else what the
   *  peer read from the screen. 1 without a backend. */
  float scale() const {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    return window_.scale();
#else
    return 1.0f;
#endif
  }

  /** [main-thread] The parameter whose control is at (x, y), measured from the
   *  editor's corner in LOGICAL units, or -1. See Component::parameterIndexAt. */
  int parameterAt(float x, float y) {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    if (isOpen() && root_) return root_->parameterIndexAt({x, y});
#else
    (void) x; (void) y;
#endif
    return -1;
  }

  /** The docked keyboard's strip: the keys and padding above and below. */
  float dockHeight() const {
    return keyboardDock_ ? GenericEditor::kKeyboardHeight + GenericEditor::kPadding * 2.0f : 0.0f;
  }

  /** The strip along the bottom edge, and the keys inside it. */
  void placeDock(float w, float h) {
    if (!keyboardDock_ || !editor_ || !editor_->keyboard()) return;
    const float strip = dockHeight();
    keyboardDock_->setBounds({0.0f, h - strip, w, strip});
    editor_->keyboard()->setBounds({GenericEditor::kPadding, GenericEditor::kPadding,
                                    w - GenericEditor::kPadding * 2.0f, GenericEditor::kKeyboardHeight});
  }

  /** The rows are laid out to the WIDTH, so a host making the editor wider has
   *  to reach the content and not only the viewport around it. The height is the
   *  content's own -- that is the whole point of scrolling. */
  void layOutContent() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    if (!custom_ && (!editor_ || !viewport_)) return;
    const float w = window_.logicalWidth(), h = window_.logicalHeight();
    if (root_) root_->setBounds({0.0f, 0.0f, w, h});
    if (border_) {
      border_->setBounds({0.0f, 0.0f, w, h});
      // Told the size the window ACTUALLY became, not the size that was asked
      // for. A host may give less than was requested, and a border still
      // measuring from the request would make the next drag jump.
      border_->setCurrentSize(w, h);
    }
    if (custom_) {
      custom_->setBounds({0.0f, 0.0f, w, h});
      return;
    }
    const float top = presetBar_ ? PresetBar::kHeight : 0.0f;
    if (presetBar_) presetBar_->setBounds({0.0f, 0.0f, w, top});
    viewport_->setBounds({0.0f, top, w, h - top - dockHeight()});
    editor_->setSize(w - ScrollBar::kThickness, editor_->preferredHeight());
    viewport_->contentResized();
    placeDock(w, h);
#endif
  }

  /**
   * One UI frame: pull the host's values in, then repaint if that changed
   * anything.
   *
   * Sync first. Repainting before syncing draws the frame BEFORE the
   * automation that arrived, which is a whole frame of lag for free.
   *
   * For a frame out of turn: an open window has a clock of its own, and with
   * this as well the plugin's editor is ticked twice.
   */
  void tick() {
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
    if (!isOpen()) return;
    const std::weak_ptr<char> still = life_; // as in open(): it may close, or destroy, all of this
    if (custom_) custom_->editorTick(clock_);
    else editor_->sync();
    if (still.expired()) return;
    window_.renderIfDirty();
#endif
  }


  /**
   * The X socket, or -1.
   *
   * Windows has WM_TIMER and a message loop the OS runs. X11 has neither: the
   * host owns the loop, and CLAP offers clap_host_posix_fd_support precisely so
   * a plugin can hand over a descriptor and be called back when something
   * arrives. A wrapper that ignores this can still pump on a timer, at up to
   * 33 ms of lag on every click.
   */
  int connectionFd() const {
#if defined(__linux__) && defined(SONORE_X11_HEADERS)
    return window_.connectionFd();
#else
    return -1;
#endif
  }

  /**
   * Drain whatever input is waiting, on platforms where the SDK has to ask.
   *
   * A no-op on Windows, where the OS delivers messages to the window procedure
   * without being asked. Calling it anyway is what lets a wrapper have one
   * code path.
   */
  void pumpEvents() {
#if defined(__linux__) && defined(SONORE_X11_HEADERS)
    if (isOpen()) window_.processEvents();
#endif
    // Nothing on Windows or macOS: both deliver input to the window without
    // being asked. Calling it anyway is what lets a wrapper have one path.
  }

  /** pumpEvents() without the editor's clock, for a wrapper that has a timer
   *  keeping that. */
  void pumpInput() {
#if defined(__linux__) && defined(SONORE_X11_HEADERS)
    if (isOpen()) window_.processInput();
#endif
  }

  /** Open now, for a test that wants to look at one. */
  PopupWindow& popup() { return popup_; }

  /** What the tooltip logic currently thinks, for the same reason. */
  TooltipManager& tooltips() { return tooltips_; }

  /**
   * What the PLUGIN declared, from its descriptor. Set before open().
   *
   * Taken rather than read, because gfx/ does not know about any particular
   * plugin -- the wrapper holds kDesc and hands the numbers down. Both halves
   * come from the same struct, so what the drag allows and what the host was
   * told cannot drift apart.
   */
  void setResizeLimits(const EditorConstraints& limits) {
    limits_ = limits;
    if (border_) applyResizeLimits();
  }

  /**
   * The user dragged an edge and this size is being ASKED for.
   *
   * Set by the wrapper, which is the only thing that can talk to the host:
   * clap_host_gui::request_resize, or IPlugFrame::resizeView. Left unset the
   * border still constrains and still reports, and nothing happens -- which is
   * the correct behaviour for a format with no way to ask.
   */
  std::function<void(int width, int height)> onRequestResize;

  /** The left button on the control of parameter `index`, before the control
   *  hears of it, for the wrapper of a host with shortcuts of its own there:
   *  Pro Tools. True means that the host took the press. Set before open(). */
  std::function<bool(int index)> onControlPressed;

  /** After each tick of the open editor's clock, about 30 a second, on the
   *  main thread. For the wrapper of a format that gives a plugin no other
   *  main-thread call to report to its host from: Audio Units. */
  std::function<void()> onClock;

  /** For tests and for the standalone, which drive components without a host.
   *  Null while a plugin's own editor is showing -- see customContent(). */
  GenericEditor* content() { return editor_.get(); }

  /**
   * Where the plugin's own editor comes from, when it has one: called by
   * open() with the host it will talk to, and a null result means "the
   * generic editor after all". Set before open(), by the wrapper, from the
   * DSP's createEditor() (see AudioProcessorEditor in plugin_editor.h).
   */
  using ContentFactory = std::function<std::unique_ptr<AudioProcessorEditor>(const EditorHost&)>;
  /** Install the factory open() asks for the plugin's own editor; an empty one,
   *  the default, means the generic editor. Read at each open(). */
  void setContentFactory(ContentFactory factory) { contentFactory_ = std::move(factory); }

  /** The plugin's own editor while it is open, else null. */
  AudioProcessorEditor* customContent() { return custom_.get(); }

  /** The generic editor's preset bar, or null: no presets offered, or the
   *  plugin's own editor showing (which puts a PresetBar where it likes). */
  PresetBar* presetBar() { return presetBar_.get(); }

  /** The border, for the tests that drive a drag without a mouse. */
  ResizableBorder* resizeBorder() { return border_.get(); }

#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
  /**
   * The platform peer. Exposed for the tests that have to ask it something only
   * it knows -- where an input method should place its candidate list, which is
   * computed from the focused component and the device scale.
   *
   * The WHOLE declaration is inside the guard, not just its body. PlatformWindow
   * is an alias that only exists when there is a backend to alias, so a method
   * merely RETURNING one fails to compile on a build without one -- which is a
   * real configuration (WSL without the X11 headers) and is what the Linux leg
   * of the gate exists to catch. It caught this.
   */
  PlatformWindow* window() { return &window_; }
#endif

private:
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
  /**
   * The editor's time, one frame further. A phone's peer calls once for every
   * frame of its screen, 60 or 120 a second, so there the time that has passed
   * is measured; counted as 33 ms each, everything moved two to four times as
   * fast. A pause -- the screen was off -- is not made up for in one frame.
   */
  double nextFrame() {
#if defined(__ANDROID__) || defined(SONORE_IOS)
    const double at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    clock_ += lastFrame_ > 0.0 ? (std::min)(at - lastFrame_, 0.1) : kTickSeconds;
    lastFrame_ = at;
#else
    clock_ = (double) (++tickCount_) * kTickSeconds;
#endif
    return clock_;
  }

  /**
   * One tooltip frame.
   *
   * The clock is counted in TICKS on a desktop rather than read from a system
   * call. The peer ticks at 33 ms there, so this advances at real speed and
   * TooltipManager stays a pure function of the time it is handed -- which is
   * what makes every one of its rules an exact test instead of a sleep. A
   * phone's peer ticks with its screen: see nextFrame().
   *
   * The counting now happens in onTick and the time arrives as an argument,
   * because the tooltip stopped being the only thing in a frame that needs to
   * know when it is.
   */
  void updateTooltip(double now) {
    if (!isOpen() || !window_.router()) return;

    // A menu is up: it covers the editor and holds the pointer, so a tooltip
    // for whatever is underneath would describe something unreachable.
    if (popup_.isOpen()) {
      if (tooltips_.clear()) tooltipWindow_.close();
      return;
    }

    const Point mouse = window_.lastMousePosition();
    if (!tooltips_.update(window_.router()->hovered(), mouse, now)) return;

    tooltipWindow_.close();
    if (!tooltips_.isVisible()) return;

    const Font font = contentFont();
    const Rect box = tooltips_.boundsFor(font);
    tooltipLabel_ = std::unique_ptr<Label>(new Label(tooltips_.text(), Justify::Centred));
    tooltipLabel_->setFont(font);
    tooltipLabel_->setInterceptsMouse(false);

    int originX = 0, originY = 0;
    desktopOriginOfWindow(&originX, &originY);
    detail::refreshDisplays(window_.handle());
    // The pointer and the box are logical; the origin and the screen are
    // device pixels (Windows). Added unconverted, a tooltip at 200% landed at
    // half the pointer's distance from the editor's corner.
    const float s = editorScale();
    // BELOW and to the right of the pointer, which is where every desktop puts
    // one: above would put it under the cursor's own hotspot and the pointer
    // would cover the first word.
    // Below and right of the pointer, then nudged back onto whichever screen
    // the pointer is on -- a tooltip near the right edge would otherwise hang
    // off it, and near the edge of a SECOND monitor would hang off that.
    const Point where = PopupMenu::placeOnScreen((float) originX + (mouse.x + 12.0f) * s,
                                                 (float) originY + (mouse.y + 8.0f) * s,
                                                 12.0f * s, box.w * s, box.h * s);
    tooltipWindow_.show(*tooltipLabel_, (int) where.x, (int) where.y, (int) box.w, (int) box.h,
                        s);
  }

  /** The face menus and tooltips are drawn in: whichever editor is showing. */
  Font contentFont() const {
    if (custom_) return custom_->font();
    return editor_ ? editor_->font() : Font();
  }

  /** Device pixels per logical one, where the platform's desktop is in device
   *  pixels: Windows, and X11, whose server knows nothing else -- at 200% a
   *  tooltip there landed at half the pointer's distance from the editor's
   *  corner, and a menu dropped half-way down the control that opened it.
   *  The macOS desktop is in points, logical already. */
  float editorScale() {
#if !defined(__APPLE__)
    const float s = window_.scale();
    return s > 0.0f ? s : 1.0f;
#else
    return 1.0f;
#endif
  }

  void desktopOriginOfWindow(int* x, int* y) {
#if defined(_WIN32)
    POINT origin{0, 0};
    ClientToScreen((HWND) window_.handle(), &origin);
    *x = (int) origin.x;
    *y = (int) origin.y;
#else
    window_.desktopOrigin(x, y);
#endif
  }

  /**
   * Turn a ComboBox into a drop-down anchored under it.
   *
   * The anchor has to be in DESKTOP coordinates, because a menu is placed
   * against the screen's edges: the box knows where it is inside the editor,
   * the editor's window knows where it is on the desktop, and only here are
   * both in scope.
   */
  void openMenuFor(ComboBox& box) {
    const std::vector<std::string>& items = box.items();
    if (items.empty()) return;

    PopupMenu menu;
    // Ids start at 1. Zero is "dismissed", so an index-as-id would make
    // choosing the first item indistinguishable from closing the menu -- and
    // the first item is the one people pick most.
    for (size_t i = 0; i < items.size(); ++i)
      menu.addItem((int) i + 1, items[i], true, (int) i == box.selectedIndex());

    float screenX = 0.0f, screenY = 0.0f, screenW = 0.0f, screenH = 0.0f;
    desktopPositionOf(box, &screenX, &screenY, &screenW, &screenH);

    ComboBox* target = &box;
    // Watched, not trusted. The menu is a window of its own and stays up
    // across the editor's ticks, and a plugin's editor that rebuilds a page
    // when automation moves the parameter it is laid out by destroys the box
    // the menu was opened from; the choice was then written into it, freed.
    // The watch goes with the callback, when the menu closes.
    std::shared_ptr<detail::DeletionWatch> alive(new detail::DeletionWatch(target));
    const float s = editorScale();
    // What the menu shows goes with it too: a box filled again meanwhile, as a
    // list of devices is when one is unplugged, has something else at that row.
    popup_.show(std::move(menu), contentFont(), screenX, screenY,
                box.bounds().h * s, screenW, screenH, [target, alive, shown = items](int id) {
                  if (id <= 0 || alive->deleted) return;
                  const int row = detail::rowNow(shown, id - 1, target->items());
                  if (row >= 0) target->setSelectedIndex(row);
                }, s);
  }

  /** Where a component sits on the desktop, and how big the desktop is. */
  void desktopPositionOf(Component& c, float* x, float* y, float* screenW, float* screenH) {
    // Inside the editor first: a component's bounds are relative to its parent,
    // and every row of the generic editor is a direct child, so one hop is
    // enough today -- but walking the chain costs nothing and does not break
    // the day a row becomes a group.
    // All the way to the ROOT, not to the editor. The editor now sits inside a
    // viewport at a negative offset, so stopping early would place a menu where
    // the row would be if nothing had ever been scrolled.
    float localX = 0.0f, localY = 0.0f;
    for (Component* p = &c; p != nullptr; p = p->parent()) {
      localX += p->bounds().x;
      localY += p->bounds().y;
    }
#if defined(_WIN32)
    // The client area is in DEVICE pixels and the layout is logical: at 200%
    // the unconverted offset dropped a menu at half the control's distance
    // from the editor's corner.
    const float s = editorScale();
    POINT origin{(LONG) (localX * s + 0.5f), (LONG) (localY * s + 0.5f)};
    ClientToScreen((HWND) window_.handle(), &origin);
    *x = (float) origin.x;
    *y = (float) origin.y;
    *screenW = (float) GetSystemMetrics(SM_CXVIRTUALSCREEN);
    *screenH = (float) GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (*screenW <= 0.0f) *screenW = (float) GetSystemMetrics(SM_CXSCREEN);
    if (*screenH <= 0.0f) *screenH = (float) GetSystemMetrics(SM_CYSCREEN);
#else
    int wx = 0, wy = 0, sw = 0, sh = 0;
    window_.desktopOrigin(&wx, &wy);
    window_.screenSize(&sw, &sh);
    // Device pixels on X11 as on Windows; the layout is logical.
    const float s = editorScale();
    *x = (float) wx + localX * s;
    *y = (float) wy + localY * s;
    *screenW = (float) sw;
    *screenH = (float) sh;
#endif
    // A screen of zero would place every menu at the origin. Better to trust
    // the anchor and let the menu hang off an edge than to pile them all in
    // one corner.
    if (!(*screenW > 0.0f)) *screenW = 1e6f;
    if (!(*screenH > 0.0f)) *screenH = 1e6f;
  }
#endif

  std::unique_ptr<GenericEditor> editor_;
  /** The plugin's own editor, instead of editor_ and the viewport. */
  std::unique_ptr<AudioProcessorEditor> custom_;
  ContentFactory contentFactory_;
  std::unique_ptr<Component> root_;
  /** The border, told what the plugin declared. */
  void applyResizeLimits() {
    border_->constrainer = constrainerFor(limits_, naturalWidth_, naturalHeight_);
    // Left and top off: a plugin editor cannot move its own frame, so those
    // two edges could only grow the window the wrong way. See resizer.h. And an
    // edge along a fixed axis is off with them: there must be none that shows a
    // resize cursor and then does nothing.
    border_->setDraggableEdges(false, false, limits_.resizableHorizontally,
                               limits_.resizableVertically);
#if defined(__ANDROID__) || defined(SONORE_IOS)
    // Nothing there is resized by an edge that cannot be seen, and a finger
    // shows no cursor to find it by: it took hold of this one in place of the
    // scroll bar under it.
    border_->setVisible(false);
#else
    border_->setVisible(limits_.resizableHorizontally || limits_.resizableVertically);
#endif
  }

  std::unique_ptr<PresetBar> presetBar_;
  std::unique_ptr<ResizableBorder> border_;
  EditorConstraints limits_;
  /** The size the editor opened at: where a fixed axis is pinned. */
  float naturalWidth_ = 0.0f, naturalHeight_ = 0.0f;
  std::unique_ptr<Viewport> viewport_;
#if defined(__ANDROID__) || defined(SONORE_IOS)
  std::unique_ptr<ViewportDragScroller> scroller_;
#endif
  /** An instrument's keyboard, docked along the bottom; null otherwise. */
  std::unique_ptr<detail::KeyboardDock> keyboardDock_;
  PopupWindow popup_;
  TooltipManager tooltips_;
  TooltipWindow tooltipWindow_;
  std::unique_ptr<Label> tooltipLabel_;
  /** What a desktop's peers tick at. */
  static constexpr double kTickSeconds = 0.033;
#if defined(__ANDROID__) || defined(SONORE_IOS)
  double lastFrame_ = 0.0;
#else
  uint64_t tickCount_ = 0;
#endif
  double clock_ = 0.0;
  std::shared_ptr<char> life_ = std::make_shared<char>();
  bool hasFont_ = false;
  CommandManager commands_;
  std::function<bool(const KeyPress&)> commandsRouterHook_;
#if defined(SONORE_HAS_NATIVE_WINDOW_BACKEND)
  PlatformWindow window_;
#endif
};

} // namespace gfx
} // namespace sonore
