// SPDX-License-Identifier: Apache-2.0
//
// Dragging files and text OUT of the editor: a MIDI clip onto a track of the
// host, a rendered loop onto the desktop.
//
//   void mouseDrag(const MouseEvent& e) override {
//     if (dragging_ || std::hypot(e.dragDistanceX(), e.dragDistanceY()) < 6.0f) return;
//     dragging_ = true;
//     performExternalDragDropOfFiles({clipOnDisk_}, [this](bool) { dragging_ = false; });
//   }
//
// ── What the two calls have in common ───────────────────────────────────────
//
// They are made from a component's mouseDown or mouseDrag, with the button
// still down: that press is what the system's drag goes on from. From there
// the pointer is the system's. The component gets a mouseUp at (-1, -1), as
// when anything else takes the pointer away, and no more of that gesture.
// A drag inside the window that was on its way is cancelled, not dropped.
// `finished` says whether somebody took what was dropped.
//
// The files have to be there already, and to stay: whoever they are dropped
// on is given their names and reads them when it likes, a DAW often after
// `finished` has said that it took them. They are always offered as copies.
//
//   Windows  DoDragDrop, on a thread that OLE can use: the thread of a
//            plugin's window is one. It runs until the drop, so `finished` has
//            been called when the call returns.
//   macOS    An NSDraggingSession, which runs beside the program: the call
//            returns at once and `finished` comes when it ends, by which time
//            the editor may have been closed. Capture nothing in it that dies
//            with the editor without a way to tell.
//   Linux    XDND, which the editor's window speaks itself, on the events its
//            host pumps to it. The call returns at once and `finished` comes
//            at the end, or when the window closes. The pointer says whether
//            what is under it will have the drop; there is no picture.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "../path_io.h"
#include "text_drag.h"

#if defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)
#include <cstdint>
#include <cstdio>

#include "../apple_platform.h"
#endif
#if !defined(_WIN32)
#include <climits>
#include <cstdlib>
#include <unistd.h>
#endif

namespace sonore {
namespace gfx {

#if defined(_WIN32)

namespace detail {

/** What CF_HDROP begins with: the shell's DROPFILES, whose header brings in
 *  the rest of the shell. The names follow it. */
struct OleDropHeader {
  DWORD namesAt;
  POINT point;
  BOOL notClient;
  BOOL wide;
};

/** Files, as a data object: CF_HDROP, which is what Explorer drags. */
class OleFileDataObject : public OleDataObject {
public:
  /** The paths as Explorer writes them: whole, and with backslashes. */
  explicit OleFileDataObject(std::vector<std::wstring> paths)
      : OleDataObject({CF_HDROP}), paths_(std::move(paths)) {}

protected:
  HGLOBAL render(CLIPFORMAT) override {
    size_t chars = 1; // the empty name that ends the list
    for (const std::wstring& p : paths_) chars += p.size() + 1;
    HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(OleDropHeader) + chars * sizeof(wchar_t));
    if (!global) return nullptr;
    char* bytes = (char*) GlobalLock(global);
    if (!bytes) {
      GlobalFree(global);
      return nullptr;
    }
    OleDropHeader head{};
    head.namesAt = sizeof(head);
    head.wide = TRUE;
    std::memcpy(bytes, &head, sizeof(head));
    char* at = bytes + sizeof(OleDropHeader);
    for (const std::wstring& p : paths_) {
      std::memcpy(at, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
      at += (p.size() + 1) * sizeof(wchar_t);
    }
    GlobalUnlock(global);
    return global;
  }

private:
  std::vector<std::wstring> paths_;
};

/** `path` whole and with backslashes, or empty when nothing is there. */
inline std::wstring oleWholePath(const std::string& path) {
  if (path.empty() || GetFileAttributesW(pathio::widenPath(path.c_str()).c_str()) == INVALID_FILE_ATTRIBUTES)
    return {};
  const std::wstring wide = pathio::widen(path.c_str());
  const DWORD needed = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
  if (needed == 0) return {};
  std::wstring whole((size_t) needed, L'\0');
  const DWORD length = GetFullPathNameW(wide.c_str(), needed, &whole[0], nullptr);
  if (length == 0 || length >= needed) return {};
  whole.resize((size_t) length);
  return whole;
}

/** Runs the system's drag of `data`, which it releases. */
inline bool oleDragOut(IDataObject* data, const std::function<void(bool)>& finished) {
  const Ole32Api& api = ole32();
  if (!api.ok() || FAILED(api.oleInitialize(nullptr))) {
    data->Release();
    return false;
  }
  auto* source = new OleDropSource();
  DWORD effect = DROPEFFECT_NONE;
  const HRESULT result = api.doDragDrop(data, source, DROPEFFECT_COPY, &effect);
  data->Release();
  source->Release();
  api.oleUninitialize();
  if (FAILED(result)) return false;
  if (finished) finished(result == DRAGDROP_S_DROP && effect != DROPEFFECT_NONE);
  return true;
}

} // namespace detail

#elif defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)

namespace detail {

template <typename Ret, typename... Args>
Ret dragMsg(id target, const char* selector, Args... args) {
  return reinterpret_cast<Ret (*)(id, SEL, Args...)>(objc_msgSend)(target, sel_registerName(selector), args...);
}
inline id dragClass(const char* name) { return (id) objc_getClass(name); }
inline id dragString(const std::string& s) {
  return dragMsg<id>(dragClass("NSString"), "stringWithUTF8String:", pathio::wellFormedUtf8(s).c_str());
}

struct DragPoint {
  double x, y;
};
struct DragRect {
  double x, y, width, height;
};

/** NSDragOperationCopy, whoever is asking. */
inline unsigned long dragOutOperation(id, SEL, id, long) { return 1ul; }

/** The session is over: the source's one job, and then it goes. */
inline void dragOutEnded(id self, SEL, id, DragPoint, unsigned long operation) {
  void* value = nullptr;
  object_getInstanceVariable(self, "sonoreFinished", &value);
  if (!value) return;
  object_setInstanceVariable(self, "sonoreFinished", nullptr);
  auto* held = static_cast<std::function<void(bool)>*>(value);
  const std::function<void(bool)> finished = std::move(*held);
  delete held;
  dragMsg<id>(self, "autorelease");
  if (finished) finished(operation != 0ul);
}

inline Class dragOutSourceClass() {
  static Class klass = [] {
    // Unique to this binary, as every class of ours is: window_cocoa.h.
    char name[96];
    std::snprintf(name, sizeof(name), "SonoreDragSource_%llx",
                  (unsigned long long) (uintptr_t) (void*) &dragOutEnded);
    if (Class existing = (Class) objc_getClass(name)) return existing;
    apple::stayLoaded((const void*) &dragOutEnded); // its methods are our code
    Class c = objc_allocateClassPair((Class) dragClass("NSObject"), name, 0);
    if (!c) return (Class) objc_getClass(name);
    class_addIvar(c, "sonoreFinished", sizeof(void*), 3, "^v");
    class_addMethod(c, sel_registerName("draggingSession:sourceOperationMaskForDraggingContext:"),
                    (IMP) dragOutOperation, "Q@:@q");
    class_addMethod(c, sel_registerName("draggingSession:endedAtPoint:operation:"), (IMP) dragOutEnded,
                    "v@:@{CGPoint=dd}Q");
    objc_registerClassPair(c);
    return c;
  }();
  return klass;
}

/**
 * Begins the session: `writers` are what goes on the pasteboard (NSURLs, or an
 * NSString) and `icons` the NSImage each is seen as, or null. From the press
 * or the drag that is being handled now, or not at all.
 */
inline bool cocoaDragOut(const std::vector<id>& writers, const std::vector<id>& icons,
                         std::function<void(bool)> finished) {
  const CocoaMouse now = cocoaMouse();
  if (!now.view || !now.event || writers.empty()) return false;
  // NSEventTypeLeftMouseDown and NSEventTypeLeftMouseDragged: AppKit throws at
  // any other.
  const unsigned long type = dragMsg<unsigned long>(now.event, "type");
  if (type != 1ul && type != 6ul) return false;

  const DragPoint inWindow = dragMsg<DragPoint>(now.event, "locationInWindow");
  const DragPoint at = dragMsg<DragPoint>(now.view, "convertPoint:fromView:", inWindow, (id) nullptr);
  id items = dragMsg<id>(dragClass("NSMutableArray"), "array");
  for (size_t i = 0; i < writers.size(); ++i) {
    id item = dragMsg<id>(dragMsg<id>(dragClass("NSDraggingItem"), "alloc"), "initWithPasteboardWriter:",
                          writers[i]);
    if (!item) continue;
    // Under the pointer, and several a little apart, as Finder fans them.
    const double off = -16.0 + 4.0 * (double) (i < 8 ? i : 8);
    dragMsg<void>(item, "setDraggingFrame:contents:", DragRect{at.x + off, at.y + off, 32.0, 32.0},
                  i < icons.size() ? icons[i] : (id) nullptr);
    dragMsg<void>(items, "addObject:", item);
    dragMsg<void>(item, "release");
  }
  if (dragMsg<unsigned long>(items, "count") == 0ul) return false;

  id source = dragMsg<id>(dragMsg<id>((id) dragOutSourceClass(), "alloc"), "init");
  if (!source) return false;
  // The reference this has to it is given back when the session ends.
  object_setInstanceVariable(source, "sonoreFinished", new std::function<void(bool)>(std::move(finished)));
  id session = dragMsg<id>(now.view, "beginDraggingSessionWithItems:event:source:", items, now.event, source);
  if (!session) {
    void* value = nullptr;
    object_getInstanceVariable(source, "sonoreFinished", &value);
    delete static_cast<std::function<void(bool)>*>(value);
    dragMsg<void>(source, "release");
    return false;
  }
  // The mouse-up goes to the session, and the component would wait for it.
  if (now.endGesture) now.endGesture(now.view);
  return true;
}

inline bool cocoaDragOutFiles(const std::vector<std::string>& paths, std::function<void(bool)> finished) {
  std::vector<id> urls, icons;
  id workspace = dragMsg<id>(dragClass("NSWorkspace"), "sharedWorkspace");
  for (const std::string& path : paths) {
    id name = dragString(path);
    id url = name ? dragMsg<id>(dragClass("NSURL"), "fileURLWithPath:", name) : (id) nullptr;
    if (!url) return false;
    urls.push_back(url);
    icons.push_back(workspace ? dragMsg<id>(workspace, "iconForFile:", name) : (id) nullptr);
  }
  return cocoaDragOut(urls, icons, std::move(finished));
}

inline bool cocoaDragOutText(const std::string& text, std::function<void(bool)> finished) {
  id string = dragString(text);
  if (!string) return false;
  id workspace = dragMsg<id>(dragClass("NSWorkspace"), "sharedWorkspace");
  id icon = workspace ? dragMsg<id>(workspace, "iconForFileType:", dragString("txt")) : (id) nullptr;
  return cocoaDragOut({string}, {icon}, std::move(finished));
}

} // namespace detail

#else

namespace detail {

/** The window whose press or drag is being handled now, and nothing between
 *  events, as CocoaMouse is on the Mac. window_x11.h fills it in; this header
 *  is without X11's. */
struct X11Mouse {
  void* window = nullptr;
  bool (*dragOut)(void* window, const std::vector<std::string>& files, const std::string& text,
                  std::function<void(bool)> finished) = nullptr;
};
inline X11Mouse& x11Mouse() {
  static X11Mouse now;
  return now;
}
struct ScopedX11Mouse {
  explicit ScopedX11Mouse(const X11Mouse& now) : before(x11Mouse()) { x11Mouse() = now; }
  ~ScopedX11Mouse() { x11Mouse() = before; }
  ScopedX11Mouse(const ScopedX11Mouse&) = delete;
  ScopedX11Mouse& operator=(const ScopedX11Mouse&) = delete;
  X11Mouse before;
};

inline bool x11DragOut(const std::vector<std::string>& files, const std::string& text,
                       std::function<void(bool)> finished) {
  const X11Mouse now = x11Mouse();
  return now.window && now.dragOut && now.dragOut(now.window, files, text, std::move(finished));
}

} // namespace detail

#endif

/**
 * Drag `paths` (UTF-8) out of the editor, as Explorer or Finder would. Call it
 * from a component's mouseDown or mouseDrag; see the top of the file.
 *
 * Returns whether a drag was made of it: false, with `finished` never called,
 * when one of the files is not there, when no button is down for it to go on
 * from, or on a system without it. `finished` gets whether somebody took them.
 */
inline bool performExternalDragDropOfFiles(const std::vector<std::string>& paths,
                                           std::function<void(bool taken)> finished = {}) {
  if (paths.empty()) return false;
#if defined(_WIN32)
  std::vector<std::wstring> whole;
  for (const std::string& path : paths) {
    whole.push_back(detail::oleWholePath(path));
    if (whole.back().empty()) return false;
  }
  return detail::oleDragOut(new detail::OleFileDataObject(std::move(whole)), finished);
#elif defined(__APPLE__)
  for (const std::string& path : paths)
    if (path.empty() || access(path.c_str(), 0 /* there at all */) != 0) return false;
  return detail::cocoaDragOutFiles(paths, std::move(finished));
#elif defined(SONORE_APPLE_SYNTAX_CHECK)
  return detail::cocoaDragOutFiles(paths, std::move(finished));
#else
  std::vector<std::string> whole;
  for (const std::string& path : paths) {
    if (path.empty() || access(path.c_str(), 0 /* there at all */) != 0) return false;
    if (path[0] == '/') {
      whole.push_back(path);
      continue;
    }
    char* resolved = realpath(path.c_str(), nullptr);
    if (!resolved) return false;
    whole.push_back(resolved);
    std::free(resolved);
  }
  return detail::x11DragOut(whole, std::string(), std::move(finished));
#endif
}

/**
 * Drag `text` (UTF-8) out of the editor, the same way. The one-argument form
 * in text_drag.h is Windows' alone and returns whether the text was taken.
 */
inline bool performExternalDragDropOfText(const std::string& text, std::function<void(bool taken)> finished) {
  if (text.empty()) return false;
#if defined(_WIN32)
  return detail::oleDragOut(new detail::OleTextDataObject(text), finished);
#elif defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)
  return detail::cocoaDragOutText(text, std::move(finished));
#else
  return detail::x11DragOut({}, pathio::wellFormedUtf8(text), std::move(finished));
#endif
}

} // namespace gfx
} // namespace sonore
