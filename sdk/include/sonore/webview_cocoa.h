// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the macOS webview backend (WKWebView).
//
// Written against the Objective-C RUNTIME rather than in Objective-C, so the
// whole SDK stays plain C++ and a generated project needs no .mm file, no
// mixed-language build, and no Xcode-specific CMake handling. Every Cocoa call
// here is objc_msgSend on a class looked up by name, which is exactly what the
// compiler emits for Objective-C anyway.
//
// Shape mirrors the other backends: an NSView the host embeds, the bridge
// injected at document start, a ~30 Hz timer, and a message handler.
//
// macOS specifics that shape this file:
//
//  - CLAP's cocoa API uses LOGICAL points, and the OS handles Retina scaling,
//    so set_scale is (correctly) ignored, as it is on Windows.
//
//  - A script message handler is an Objective-C object with a required method.
//    There is no such class in the frameworks, so one is REGISTERED at runtime
//    with a C function as its implementation. That is the standard way to do
//    this without writing Objective-C, and it is why the file needs
//    objc/runtime.h.
//
//  - The webview is added as a subview of the host's NSView and pinned with an
//    autoresizing mask, so a host resizing its window resizes the page without
//    a round trip through set_size.
//
//  - alert(), confirm() and prompt() in a page do nothing unless the app shows
//    them: confirm() says no without asking. So they are asked here, over the
//    editor's window: a sheet on a Mac, an alert on an iPhone. Never a modal
//    loop, which would hold up the host. Only the page waits.
#pragma once

#if defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)

#include <dlfcn.h>
#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "apple_block.h"
#include "apple_platform.h"
#include "gui.h"
#include "path_io.h"

namespace sonore {
namespace cocoa {

// objc_msgSend must be called through a correctly-typed function pointer: it is
// a trampoline, and calling it with the wrong signature corrupts arguments on
// arm64 (where variadic and regular calls use different registers).
template <typename Ret, typename... Args>
inline Ret msg(id target, SEL selector, Args... args) {
  using Fn = Ret (*)(id, SEL, Args...);
  return reinterpret_cast<Fn>(objc_msgSend)(target, selector, args...);
}

inline id cls(const char* name) { return (id) objc_getClass(name); }

/** An autoreleased NSString from UTF-8. */
inline id nsString(const std::string& s) {
  id str = msg<id>(cls("NSString"), sel_registerName("stringWithUTF8String:"),
                   pathio::wellFormedUtf8(s).c_str());
  return str;
}

inline std::string fromNsString(id str) {
  if (!str) return std::string();
  const char* utf8 = msg<const char*>(str, sel_registerName("UTF8String"));
  return utf8 ? std::string(utf8) : std::string();
}

struct CGPointStruct { double x, y; };
struct CGSizeStruct { double width, height; };
struct CGRectStruct { CGPointStruct origin; CGSizeStruct size; };

/** The message handler class, registered once. Its `userContentController:
 *  didReceiveScriptMessage:` forwards to the host that owns it. */
class WebViewHost;
inline void handleScriptMessage(id self, SEL, id, id message);
inline void decideNavigationPolicy(id self, SEL, id webView, id action, id decisionHandler);
inline void pageProcessEnded(id self, SEL, id webView);
inline void askAlert(id self, SEL, id webView, id message, id frame, id completionHandler);
inline void askConfirm(id self, SEL, id webView, id message, id frame, id completionHandler);
inline void askPrompt(id self, SEL, id webView, id message, id text, id frame, id completionHandler);
inline void startSchemeTask(id self, SEL, id webView, id task);
inline void stopSchemeTask(id self, SEL, id webView, id task);
inline BOOL performDrop(id self, SEL, id sender);
inline BOOL performPageShortcut(id self, SEL, id event);
inline id undoManagerOfPage(id self, SEL);

/** A runtime class name that is unique to THIS binary.
 *
 *  The Objective-C runtime has one namespace per process. Two plugins built
 *  from different SDK versions, loaded into one host, would both register
 *  "SonoreScriptHandler": the second finds the first's class and uses it,
 *  with method implementations that live in the OTHER binary -- and when that
 *  binary unloads, every message into the class jumps into freed code. The
 *  address of a function in this image is unique per load, so the name is
 *  too (the Win32 window class does the same with its module handle). */
inline const char* uniqueClassName(const char* base, void* inThisImage, char* out, size_t cap) {
  std::snprintf(out, cap, "%s_%llx", base, (unsigned long long) (uintptr_t) inThisImage);
  return out;
}

inline Class messageHandlerClass() {
  static Class klass = [] {
    char name[96];
    uniqueClassName("SonoreScriptHandler", (void*) &handleScriptMessage, name, sizeof(name));
    apple::stayLoaded((const void*) &handleScriptMessage); // its methods are our code
    Class c = objc_allocateClassPair((Class) cls("NSObject"), name, 0);
    if (!c) return (Class) objc_getClass(name); // already registered by this image
    class_addMethod(c, sel_registerName("userContentController:didReceiveScriptMessage:"),
                    (IMP) handleScriptMessage, "v@:@@");
    // The same object is the view's navigation delegate (WKNavigationDelegate
    // is looked up by selector, so no protocol needs declaring).
    class_addMethod(c, sel_registerName("webView:decidePolicyForNavigationAction:decisionHandler:"),
                    (IMP) decideNavigationPolicy, "v@:@@@?");
    class_addMethod(c, sel_registerName("webViewWebContentProcessDidTerminate:"),
                    (IMP) pageProcessEnded, "v@:@");
    // And its WKUIDelegate, for what the page asks. Without the method that
    // makes a new web view: window.open opens nothing.
    class_addMethod(c, sel_registerName("webView:runJavaScriptAlertPanelWithMessage:initiatedByFrame:completionHandler:"),
                    (IMP) askAlert, "v@:@@@@?");
    class_addMethod(c, sel_registerName("webView:runJavaScriptConfirmPanelWithMessage:initiatedByFrame:completionHandler:"),
                    (IMP) askConfirm, "v@:@@@@?");
    class_addMethod(c, sel_registerName("webView:runJavaScriptTextInputPanelWithPrompt:defaultText:initiatedByFrame:"
                                        "completionHandler:"),
                    (IMP) askPrompt, "v@:@@@@@?");
    // And the view's WKURLSchemeHandler, which serves the page's folder
    // under sonore-ui:// (ui_assets.h). The protocol is declared when the
    // runtime has it, in case a WebKit ever checks conformance rather than
    // selectors.
    class_addMethod(c, sel_registerName("webView:startURLSchemeTask:"), (IMP) startSchemeTask, "v@:@@");
    class_addMethod(c, sel_registerName("webView:stopURLSchemeTask:"), (IMP) stopSchemeTask, "v@:@@");
    if (Protocol* scheme = objc_getProtocol("WKURLSchemeHandler")) class_addProtocol(c, scheme);
    // One instance variable: the WebViewHost that should receive the message.
    class_addIvar(c, "owner", sizeof(void*), (uint8_t) log2(sizeof(void*)), "^v");
    objc_registerClassPair(c);
    return c;
  }();
  return klass;
}

/** WKWebView, but for two things. The paths of the files dropped on it are
 *  kept for the page to ask for by number (sonore.loadDropped): the page is
 *  given the files without them. And Command with C, X, V, A or Z is the text
 *  field's while one is being typed in, instead of the host's menu's; undo is
 *  the page's own, apart from the project's. */
inline Class pageViewClass(Class webView) {
  static Class klass = [webView] {
    // iOS has no such method, and no such drop.
    if (!class_getInstanceMethod(webView, sel_registerName("performDragOperation:"))) return webView;
    char name[96];
    uniqueClassName("SonoreWebView", (void*) &performDrop, name, sizeof(name));
    apple::stayLoaded((const void*) &performDrop);
    Class c = objc_allocateClassPair(webView, name, 0);
    if (!c) return objc_getClass(name) ? (Class) objc_getClass(name) : webView;
    class_addMethod(c, sel_registerName("performDragOperation:"), (IMP) performDrop, "c@:@");
    class_addMethod(c, sel_registerName("performKeyEquivalent:"), (IMP) performPageShortcut, "c@:@");
    class_addMethod(c, sel_registerName("undoManager"), (IMP) undoManagerOfPage, "@@:");
    class_addIvar(c, "sonoreUndo", sizeof(void*), (uint8_t) log2(sizeof(void*)), "^v");
    class_addIvar(c, "sonoreOwner", sizeof(void*), (uint8_t) log2(sizeof(void*)), "^v");
    objc_registerClassPair(c);
    return c;
  }();
  return klass;
}

/**
 * A WKWebView inside an NSView the host embeds.
 */
class WebViewHost {
public:
  std::function<void(const BridgeMessage&)> onMessage;
  /**
   * Whether the PAGE wants the keyboard. False by default, because a webview
   * with focus swallows every keystroke and the spacebar is transport in
   * every DAW there is.
   *
   * The FLAG is here on every backend so a wrapper does not have to know
   * which one it is talking to. This one has nothing to do about it: WebKit
   * asks the page first and hands a key nobody used to the view above, the
   * host's, and the bridge cancels the keys that are not to go there (see
   * bridgeScript in gui.h).
   */
  bool captureKeys = false;

  std::function<void()> onTick;

  ~WebViewHost() {
    onMessage = nullptr; // whoever it told is being destroyed too
    destroy();
  }

  /** The folder the page is served with, for a page that is not the
   *  plugin's own (see webview_win32.h). Before create(). */
  void setAssets(const UiAssets* assets) { assets_ = assets; }

  /** Where the page is served (sonore-ui://...), or empty when it is loaded
   *  as a string: the one address besides webviewMayNavigate's it may be at. */
  const std::string& servedPage() const { return pageUri_; }

  bool create(void* parentNsView, uint32_t width, uint32_t height, std::string html,
              std::string bridge, std::string userDataName) {
    if (webview_) return true;
    status_.clear(); // the last editor's trouble, not this one's
    width_ = width;
    height_ = height;
    if (!assets_) assets_ = registeredUiAssets();

    id configClass = cls("WKWebViewConfiguration");
    id controllerClass = cls("WKUserContentController");
    id scriptClass = cls("WKUserScript");
    id webviewClass = cls("WKWebView");
    if (!configClass || !controllerClass || !scriptClass || !webviewClass) {
      status_ = "WebKit is not available on this system";
      std::fprintf(stderr, "[sonore:webview] %s\n", status_.c_str());
      return false;
    }

    id config = msg<id>(msg<id>(configClass, sel_registerName("alloc")),
                        sel_registerName("init"));
    id controller = msg<id>(msg<id>(controllerClass, sel_registerName("alloc")),
                            sel_registerName("init"));

    // The bridge, injected at document START so it exists before page script.
    // WKUserScriptInjectionTimeAtDocumentStart == 0.
    id script = msg<id>(
        msg<id>(scriptClass, sel_registerName("alloc")),
        sel_registerName("initWithSource:injectionTime:forMainFrameOnly:"),
        nsString(bridge), (long) 0, (BOOL) YES);
    msg<void>(controller, sel_registerName("addUserScript:"), script);
    msg<void>(script, sel_registerName("release")); // the controller holds it now

    // The channel the bridge posts to: window.webkit.messageHandlers.sonore
    handler_ = msg<id>(msg<id>((id) messageHandlerClass(), sel_registerName("alloc")),
                       sel_registerName("init"));
    object_setInstanceVariable(handler_, "owner", this);
    msg<void>(controller, sel_registerName("addScriptMessageHandler:name:"), handler_,
              nsString("sonore"));

    // A page with a folder is served under sonore-ui://<the plugin's origin
    // label>/, so its modules and files load by relative URL; the handler is
    // the same object, and the configuration must have it before the view
    // is made from it.
    if (assets_) {
      msg<void>(config, sel_registerName("setURLSchemeHandler:forURLScheme:"), handler_, nsString(kUiScheme));
      pageUri_ = std::string(kUiScheme) + "://" + uiOriginLabel(userDataName) + "/editor.html";
    }
    page_ = std::move(html); // kept to serve, and to load again (pageDied)

    msg<void>(config, sel_registerName("setUserContentController:"), controller);
    msg<void>(controller, sel_registerName("release")); // the configuration holds it now

    const CGRectStruct frame{{0.0, 0.0}, {(double) width, (double) height}};
    using NewWebView = id (*)(id, SEL, CGRectStruct, id);
    webview_ = reinterpret_cast<NewWebView>(objc_msgSend)(
        msg<id>((id) pageViewClass((Class) webviewClass), sel_registerName("alloc")),
        sel_registerName("initWithFrame:configuration:"), frame, config);
    // The web view copied what it needs from the configuration; ours was +1
    // from alloc and, in plain C++, nobody else was ever going to release it.
    msg<void>(config, sel_registerName("release"));
    if (!webview_) {
      status_ = "WKWebView could not be created";
      std::fprintf(stderr, "[sonore:webview] %s\n", status_.c_str());
      return false;
    }

    object_setInstanceVariable(webview_, "sonoreOwner", this);
    undo_ = msg<id>(msg<id>(cls("NSUndoManager"), sel_registerName("alloc")), sel_registerName("init"));
    object_setInstanceVariable(webview_, "sonoreUndo", undo_);

    // The page stays the page (webviewMayNavigate). The delegate properties are
    // weak; handler_ is what keeps the object alive.
    msg<void>(webview_, sel_registerName("setNavigationDelegate:"), handler_);
    msg<void>(webview_, sel_registerName("setUIDelegate:"), handler_);

    // Fill the parent as it resizes: NSViewWidthSizable | NSViewHeightSizable.
    msg<void>(webview_, sel_registerName("setAutoresizingMask:"), (unsigned long) (2 | 16));

    id parent = (id) parentNsView;
    msg<void>(parent, sel_registerName("addSubview:"), webview_);
    loadPage(page_);

    // The UI clock, as an NSTimer on the main run loop.
    timer_ = msg<id>(cls("NSTimer"),
                     sel_registerName("scheduledTimerWithTimeInterval:repeats:block:"),
                     (double) 0.033, (BOOL) YES, makeTimerBlock());
    // In the COMMON modes too: a scheduled timer fires in the default mode
    // only, and the editor froze while a host held its loop in a modal or
    // mouse-tracking mode -- a menu open, a fader dragged, a dialog up.
    // NSRunLoopCommonModes is the string "kCFRunLoopCommonModes".
    if (timer_) {
      id loop = msg<id>(cls("NSRunLoop"), sel_registerName("currentRunLoop"));
      if (loop)
        msg<void>(loop, sel_registerName("addTimer:forMode:"), timer_,
                  nsString("kCFRunLoopCommonModes"));
    }
    ready_ = true;
    return true;
  }

  void destroy() {
    closeDialog();
    holds_.letGo(onMessage);
    holds_.setShown(true, nullptr); // the next one is, until it is hidden
    if (timer_) {
      msg<void>(timer_, sel_registerName("invalidate"));
      timer_ = nullptr;
    }
    // The handler's owner pointer is cleared FIRST. WebKit's content process
    // may still deliver a queued script message after the view is torn down,
    // and a handler whose owner is a destroyed WebViewHost would hand it a
    // freed object.
    if (webview_) msg<void>(webview_, sel_registerName("setNavigationDelegate:"), (id) nullptr);
    if (webview_) msg<void>(webview_, sel_registerName("setUIDelegate:"), (id) nullptr);
    if (webview_) object_setInstanceVariable(webview_, "sonoreOwner", nullptr);
    if (webview_) object_setInstanceVariable(webview_, "sonoreUndo", nullptr);
    if (undo_) msg<void>(undo_, sel_registerName("release"));
    undo_ = nullptr;
    dropped_.clear();
    if (handler_) {
      object_setInstanceVariable(handler_, "owner", nullptr);
      msg<void>(handler_, sel_registerName("release"));
      handler_ = nullptr;
    }
    if (webview_) {
      // WebKit's note of a handler holds the controller it was added to, which
      // holds the note: neither goes until the handler is taken out by name,
      // and each editor opened left the two behind with the page's script.
      if (id config = msg<id>(webview_, sel_registerName("configuration")))
        if (id controller = msg<id>(config, sel_registerName("userContentController")))
          msg<void>(controller, sel_registerName("removeScriptMessageHandlerForName:"), nsString("sonore"));
      msg<void>(webview_, sel_registerName("removeFromSuperview"));
      msg<void>(webview_, sel_registerName("release")); // ours from alloc/init
      webview_ = nullptr;
    }
    ready_ = false;
    captureKeys = false; // the page that asked is gone (see webview_win32.h)
    pageUri_.clear();
    std::string().swap(page_);
    deaths_ = 0;
  }

  bool ready() const { return ready_; }

  /** The answer to a request on this view's scheme: the page, a file of the
   *  folder, or nothing (a 404). */
  bool lookUp(const std::string& path, const unsigned char*& data, size_t& size, std::string& mime) const {
    if (uiAssetPath(path) == "editor.html" && !page_.empty()) {
      data = (const unsigned char*) page_.data();
      size = page_.size();
      mime = "text/html; charset=utf-8";
      return true;
    }
    if (const UiAsset* asset = assets_ ? assets_->find(path) : nullptr) {
      data = asset->data;
      size = asset->size;
      mime = uiMimeFor(asset->path);
      return true;
    }
    return false;
  }
  /** The platform window this view lives in, as an opaque handle: an HWND on
   *  Windows, a GtkWidget* under GTK, an NSView* on macOS. Only a modal
   *  dialog needs it, and only so the dialog is owned by the editor rather
   *  than floating loose behind the DAW. */
  void* nativeWindow() const { return (void*) webview_; }
  const std::string& status() const { return status_; }
  void* handle() const { return webview_; }

  void setSize(uint32_t width, uint32_t height) {
    width_ = width;
    height_ = height;
    if (!webview_) return;
    const CGRectStruct frame{{0.0, 0.0}, {(double) width, (double) height}};
    using SetFrame = void (*)(id, SEL, CGRectStruct);
    reinterpret_cast<SetFrame>(objc_msgSend)(webview_, sel_registerName("setFrame:"), frame);
  }

  void setVisible(bool visible) {
    holds_.setShown(visible, onMessage);
    if (!visible) closeDialog();
    if (webview_) msg<void>(webview_, sel_registerName("setHidden:"), (BOOL) (visible ? NO : YES));
  }

  void eval(const std::string& js) {
    if (js.empty() || !ready_ || !webview_) return; // an empty script still wakes the page
    msg<void>(webview_, sel_registerName("evaluateJavaScript:completionHandler:"),
              nsString(js), (id) nullptr);
  }

  /**
   * The page's process has gone: it crashed, ran out of memory, or was
   * ended. The view stays, blank, until it is given a page again -- so it
   * is, as webview_gtk.h does it, and past three times within a minute of
   * each other it says so instead. The page says ready as it does at every
   * load and is told the plugin's values then. Called by the handler class.
   */
  void pageDied() {
    closeDialog();
    holds_.letGo(onMessage);
    if (!webview_) return;
    captureKeys = false; // the page that asked is gone
    const double now = nowSeconds();
    if (now - diedAt_ > 60.0) deaths_ = 0;
    diedAt_ = now;
    if (++deaths_ <= 3) return loadPage(page_);
    status_ = "the page keeps stopping";
    std::fprintf(stderr, "[sonore:webview] %s\n", status_.c_str());
    msg<void>(webview_, sel_registerName("loadHTMLString:baseURL:"),
              nsString("<!doctype html><body style='background:#16181c;color:#c8ccd2;"
                       "font:14px sans-serif;padding:24px'>This interface keeps stopping. "
                       "Close the window and open it again."),
              (id) nullptr);
  }

  /** Called by the registered handler class. */
  void deliver(const std::string& json) {
    if (!onMessage) return;
    BridgeMessage message = parseBridgeMessage(json);
    if (message.kind == BridgeMessage::Kind::Dropped) {
      std::string path;
      if (message.index >= 0 && (size_t) message.index < dropped_.size()) path.swap(dropped_[(size_t) message.index]);
      if (!takeDropped(message, std::move(path))) return;
    }
    holds_.deliver(onMessage, message);
  }

  /** Files were dropped on the page. It hears of the drop after this, in its
   *  own process, and asks for them then; each can be asked for once. */
  void filesDropped(std::vector<std::string> paths) { dropped_ = std::move(paths); }

  enum class Question { Alert, Confirm, Prompt };

  /** The page asks, and waits until `answer`, a block, is called. That has to
   *  happen once and only once, whatever becomes of the dialog: WebKit throws
   *  when it does not, and a page never told waits for ever. Called by the
   *  handler class. */
  void ask(Question question, const std::string& message, const std::string& text, id answer) {
    closeDialog();
    question_ = question;
    answer_ = msg<id>(answer, sel_registerName("copy"));
    if (!showDialog(message, text)) closeDialog();
  }

private:
  using DialogBlock = detail::BlockLiteral<WebViewHost*, void (*)(void*, long)>;
  using ActionBlock = detail::BlockLiteral<WebViewHost*, void (*)(void*, id)>;

  /** The dialog, over the editor's window. False where it cannot be seen. */
  bool showDialog(const std::string& message, const std::string& text) {
    id window = webview_ ? msg<id>(webview_, sel_registerName("window")) : nullptr;
    if (!window || msg<BOOL>(webview_, sel_registerName("isHidden"))) return false;
    dialogOver_ = window;
    return cls("NSAlert") ? showSheet(window, message, text) : showAlert(window, message, text);
  }

  /** macOS. */
  bool showSheet(id window, const std::string& message, const std::string& text) {
    // A second sheet would wait behind the first, and the page with it.
    if (!msg<BOOL>(window, sel_registerName("isVisible")) || msg<id>(window, sel_registerName("attachedSheet")))
      return false;
    if (!detail::makeHeapBlock(sheetBlock_, &WebViewHost::sheetEnded, this)) return false;
    dialog_ = msg<id>(msg<id>(cls("NSAlert"), sel_registerName("alloc")), sel_registerName("init"));
    msg<void>(dialog_, sel_registerName("setMessageText:"), nsString(message));
    msg<id>(dialog_, sel_registerName("addButtonWithTitle:"), nsString("OK"));
    if (question_ != Question::Alert) msg<id>(dialog_, sel_registerName("addButtonWithTitle:"), nsString("Cancel"));
    if (question_ == Question::Prompt) {
      using NewField = id (*)(id, SEL, CGRectStruct);
      field_ = reinterpret_cast<NewField>(objc_msgSend)(msg<id>(cls("NSTextField"), sel_registerName("alloc")),
                                                        sel_registerName("initWithFrame:"),
                                                        CGRectStruct{{0.0, 0.0}, {260.0, 24.0}});
      msg<void>(field_, sel_registerName("setStringValue:"), nsString(text));
      msg<void>(dialog_, sel_registerName("setAccessoryView:"), field_);
      msg<void>(msg<id>(dialog_, sel_registerName("window")), sel_registerName("setInitialFirstResponder:"), field_);
    }
    msg<void>(dialog_, sel_registerName("beginSheetModalForWindow:completionHandler:"), window, (id) sheetBlock_);
    return true;
  }

  /** iOS. */
  bool showAlert(id window, const std::string& message, const std::string& text) {
    id controllerClass = cls("UIViewController");
    if (!controllerClass || !cls("UIAlertController")) return false;
    // The controller the page is in, and over it whatever it shows already.
    id over = webview_;
    while (over && !msg<BOOL>(over, sel_registerName("isKindOfClass:"), controllerClass))
      over = msg<id>(over, sel_registerName("nextResponder"));
    if (!over) over = msg<id>(window, sel_registerName("rootViewController"));
    if (!over) return false;
    while (id next = msg<id>(over, sel_registerName("presentedViewController"))) over = next;
    if (!detail::makeHeapBlock(okBlock_, &WebViewHost::okPressed, this) ||
        !detail::makeHeapBlock(cancelBlock_, &WebViewHost::cancelPressed, this))
      return false;
    dialog_ = msg<id>(cls("UIAlertController"), sel_registerName("alertControllerWithTitle:message:preferredStyle:"),
                      (id) nullptr, nsString(message), (long) 1);
    msg<id>(dialog_, sel_registerName("retain"));
    if (question_ == Question::Prompt) {
      msg<void>(dialog_, sel_registerName("addTextFieldWithConfigurationHandler:"), (id) nullptr);
      field_ = msg<id>(msg<id>(dialog_, sel_registerName("textFields")), sel_registerName("firstObject"));
      msg<id>(field_, sel_registerName("retain"));
      msg<void>(field_, sel_registerName("setText:"), nsString(text));
    }
    const auto button = [this](const char* title, long style, ActionBlock* pressed) {
      msg<void>(dialog_, sel_registerName("addAction:"),
                msg<id>(cls("UIAlertAction"), sel_registerName("actionWithTitle:style:handler:"), nsString(title),
                        style, (id) pressed));
    };
    if (question_ != Question::Alert) button("Cancel", 1, cancelBlock_);
    button("OK", 0, okBlock_);
    msg<void>(over, sel_registerName("presentViewController:animated:completion:"), dialog_, (BOOL) YES, (id) nullptr);
    // UIKit refuses one now and then, while another comes or goes, and says so
    // in the log alone.
    return msg<id>(dialog_, sel_registerName("presentingViewController")) != nullptr;
  }

  // What the dialogs call. The host is null when they are late: it took its
  // block back.
  static void sheetEnded(void* block, long response) {
    WebViewHost* host = static_cast<DialogBlock*>(block)->capture;
    if (!host) return;
    // Off the window before the page hears: what it asks next is another sheet,
    // and AppKit takes this one away only after this returns.
    msg<void>(msg<id>(host->dialog_, sel_registerName("window")), sel_registerName("orderOut:"), (id) nullptr);
    host->dialogEnded(response == 1000); // NSAlertFirstButtonReturn
  }
  static void okPressed(void* block, id) {
    WebViewHost* host = static_cast<ActionBlock*>(block)->capture;
    if (host) host->dialogEnded(true);
  }
  static void cancelPressed(void* block, id) {
    WebViewHost* host = static_cast<ActionBlock*>(block)->capture;
    if (host) host->dialogEnded(false);
  }

  /** The user has answered, or nobody will. */
  void dialogEnded(bool ok) {
    id typed = nullptr;
    if (field_ && ok)
      typed = msg<id>(field_, sel_registerName(cls("NSAlert") ? "stringValue" : "text"));
    detail::releaseHeapBlock(sheetBlock_);
    detail::releaseHeapBlock(okBlock_);
    detail::releaseHeapBlock(cancelBlock_);
    id block = answer_;
    answer_ = nullptr;
    if (block) {
      struct BlockHeader {
        void* isa;
        int flags;
        int reserved;
        void* invoke;
      };
      void* const invoke = reinterpret_cast<BlockHeader*>(block)->invoke;
      if (question_ == Question::Alert) reinterpret_cast<void (*)(void*)>(invoke)(block);
      else if (question_ == Question::Confirm)
        reinterpret_cast<void (*)(void*, BOOL)>(invoke)(block, (BOOL) (ok ? YES : NO));
      else reinterpret_cast<void (*)(void*, id)>(invoke)(block, ok ? (typed ? typed : nsString("")) : nullptr);
      msg<void>(block, sel_registerName("release"));
    }
    if (field_) msg<void>(field_, sel_registerName("release"));
    if (dialog_) msg<void>(dialog_, sel_registerName("release"));
    field_ = dialog_ = dialogOver_ = nullptr;
  }

  /** Take down what the page asked, unanswered: the page is told no. */
  void closeDialog() {
    id dialog = dialog_;
    if (dialog) msg<id>(dialog, sel_registerName("retain"));
    dialogEnded(false); // first: what is taken down now has nobody left to tell
    if (!dialog) return;
    if (cls("NSAlert")) {
      id sheet = msg<id>(dialog, sel_registerName("window"));
      if (id over = msg<id>(sheet, sel_registerName("sheetParent")))
        msg<void>(over, sel_registerName("endSheet:"), sheet);
      msg<void>(sheet, sel_registerName("orderOut:"), (id) nullptr);
    } else if (msg<id>(dialog, sel_registerName("presentingViewController"))) {
      msg<void>(dialog, sel_registerName("dismissViewControllerAnimated:completion:"), (BOOL) NO, (id) nullptr);
    }
    msg<void>(dialog, sel_registerName("release"));
  }

  void loadPage(const std::string& html) {
    if (pageUri_.empty()) {
      msg<void>(webview_, sel_registerName("loadHTMLString:baseURL:"), nsString(html), (id) nullptr);
      return;
    }
    id url = msg<id>(cls("NSURL"), sel_registerName("URLWithString:"), nsString(pageUri_));
    id request = url ? msg<id>(cls("NSURLRequest"), sel_registerName("requestWithURL:"), url) : nullptr;
    if (request) msg<id>(webview_, sel_registerName("loadRequest:"), request);
  }

  static double nowSeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  /** An Objective-C block wrapping our tick. Blocks are a struct with a
   *  function pointer: building one by hand avoids requiring the Blocks
   *  runtime extension in a plain C++ translation unit. */
  struct BlockLiteral {
    void* isa;
    int flags;
    int reserved;
    void (*invoke)(void*, id);
    struct Descriptor {
      unsigned long reserved;
      unsigned long size;
    }* descriptor;
    WebViewHost* host;
  };

  static void invokeTimerBlock(void* block, id /*timer*/) {
    auto* self = static_cast<BlockLiteral*>(block)->host;
    if (!self) return;
    // The window it was asked over may go without a word: the host closed it, or
    // put the view in another one.
    if (self->dialog_ && msg<id>(self->webview_, sel_registerName("window")) != self->dialogOver_) self->closeDialog();
    if (self->onTick) self->onTick();
  }

  id makeTimerBlock() {
    static BlockLiteral::Descriptor descriptor{0, sizeof(BlockLiteral)};
    timerBlock_.isa = (void*) dlsymGlobalStackBlock();
    // BLOCK_IS_GLOBAL (1 << 28): without it Block_copy treats this as a stack
    // block and copies it to the heap, which happens to work, but only by
    // accident of our layout. Global blocks are returned as-is, which is what
    // a struct with process lifetime actually is.
    timerBlock_.flags = 1 << 28;
    timerBlock_.reserved = 0;
    timerBlock_.invoke = &WebViewHost::invokeTimerBlock;
    timerBlock_.descriptor = &descriptor;
    timerBlock_.host = this;
    return (id) &timerBlock_;
  }

  /** _NSConcreteGlobalBlock, the isa every literal block carries. Resolved
   *  at runtime like every other Apple symbol in this file -- a block-scope
   *  extern declaration mangles into THIS namespace and never links (the
   *  first bug macOS CI ever caught here). */
  static void* dlsymGlobalStackBlock() {
    return dlsym(RTLD_DEFAULT, "_NSConcreteGlobalBlock");
  }

  id webview_ = nullptr;
  id undo_ = nullptr;                // what was typed in the page, and nothing else
  std::vector<std::string> dropped_; // the last drop's paths, as the page numbers them
  id handler_ = nullptr;
  id timer_ = nullptr;
  /** What the page asks: the dialog, its text field, the window it is over
   *  (only compared, never told anything), the block that has the answer to
   *  it, and the dialog's own blocks. */
  Question question_ = Question::Alert;
  id dialog_ = nullptr, field_ = nullptr, dialogOver_ = nullptr, answer_ = nullptr;
  DialogBlock* sheetBlock_ = nullptr;
  ActionBlock *okBlock_ = nullptr, *cancelBlock_ = nullptr;
  /** The folder, the page kept to serve, and where it is served. */
  const UiAssets* assets_ = nullptr;
  std::string page_, pageUri_;
  /** What the page holds, let go of when it goes. */
  bridgedetail::PageHolds holds_;
  /** Times the page's process died in a row, and when it last did. */
  int deaths_ = 0;
  double diedAt_ = 0.0;
  BlockLiteral timerBlock_{};
  uint32_t width_ = 700, height_ = 420;
  bool ready_ = false;
  std::string status_;
};

inline void handleScriptMessage(id self, SEL, id, id message) {
  void* owner = nullptr;
  object_getInstanceVariable(self, "owner", &owner);
  if (!owner) return;
  // From the page's own document only: the channel is reachable from every
  // frame, and the bridge is injected into the main one alone.
  id frame = msg<id>(message, sel_registerName("frameInfo"));
  if (!frame || !msg<BOOL>(frame, sel_registerName("isMainFrame"))) return;
  // A string, or nothing. The bridge always posts one, but a page may call
  // window.webkit.messageHandlers.sonore.postMessage itself, with an object:
  // WebKit hands that over as an NSDictionary, UTF8String is not a method
  // of it, and the NSInvalidArgumentException unwound through C++ frames
  // and took the host down.
  id body = msg<id>(message, sel_registerName("body"));
  if (!body || !msg<BOOL>(body, sel_registerName("isKindOfClass:"), (Class) objc_getClass("NSString")))
    return;
  static_cast<WebViewHost*>(owner)->deliver(fromNsString(body));
}

/** WKNavigationDelegate's word that the page's process has ended. */
inline void pageProcessEnded(id self, SEL, id) {
  void* owner = nullptr;
  object_getInstanceVariable(self, "owner", &owner);
  if (owner) static_cast<WebViewHost*>(owner)->pageDied();
}

/** WKUIDelegate's three questions. A handler whose host has gone says no. */
inline void askFor(id self, WebViewHost::Question question, id message, id text, id answer) {
  void* owner = nullptr;
  object_getInstanceVariable(self, "owner", &owner);
  WebViewHost nobody;
  WebViewHost* host = owner ? static_cast<WebViewHost*>(owner) : &nobody;
  host->ask(question, fromNsString(message), fromNsString(text), answer);
}
inline void askAlert(id self, SEL, id, id message, id, id completionHandler) {
  askFor(self, WebViewHost::Question::Alert, message, nullptr, completionHandler);
}
inline void askConfirm(id self, SEL, id, id message, id, id completionHandler) {
  askFor(self, WebViewHost::Question::Confirm, message, nullptr, completionHandler);
}
inline void askPrompt(id self, SEL, id, id message, id text, id, id completionHandler) {
  askFor(self, WebViewHost::Question::Prompt, message, text, completionHandler);
}

/** WKNavigationDelegate's policy method: allow only what webviewMayNavigate
 *  allows. The decision handler is a block, called through its invoke
 *  pointer, which follows isa, flags and reserved in every block's layout.
 *  WKNavigationActionPolicyCancel is 0, Allow is 1. */
inline void decideNavigationPolicy(id self, SEL, id, id action, id decisionHandler) {
  id request = action ? msg<id>(action, sel_registerName("request")) : nullptr;
  id url = request ? msg<id>(request, sel_registerName("URL")) : nullptr;
  id text = url ? msg<id>(url, sel_registerName("absoluteString")) : nullptr;
  // The served page itself (and its reload) besides webviewMayNavigate's;
  // another file of the folder is not a page to go to.
  void* owner = nullptr;
  object_getInstanceVariable(self, "owner", &owner);
  const std::string address = text ? fromNsString(text) : std::string();
  const auto* host = static_cast<const WebViewHost*>(owner);
  const bool allowed = text && (webviewMayNavigate(address) ||
                                (host && !host->servedPage().empty() && host->servedPage() == address));
  struct BlockHeader {
    void* isa;
    int flags;
    int reserved;
    void (*invoke)(void*, long);
  };
  auto* block = reinterpret_cast<BlockHeader*>(decisionHandler);
  if (block && block->invoke) block->invoke(block, allowed ? 1L : 0L);
}

/** WKURLSchemeHandler: a request on sonore-ui://, answered at once from the
 *  owner's page and folder with a real HTTP response -- 200 and the file's
 *  type, 206 and a part of it, or 404 -- so fetch() sees a status and a module its JavaScript type.
 *  Answered synchronously, so a stop can never arrive between the start and
 *  the answer, and there is nothing for stopSchemeTask to cancel. */
inline void startSchemeTask(id self, SEL, id, id task) {
  void* owner = nullptr;
  object_getInstanceVariable(self, "owner", &owner);
  id request = task ? msg<id>(task, sel_registerName("request")) : nullptr;
  id url = request ? msg<id>(request, sel_registerName("URL")) : nullptr;
  id text = url ? msg<id>(url, sel_registerName("absoluteString")) : nullptr;
  if (!url) return;
  std::string host, path;
  uiSplitSchemeUrl(fromNsString(text), host, path);
  const unsigned char* data = nullptr;
  size_t size = 0;
  std::string mime = "text/plain; charset=utf-8";
  const bool found = owner && static_cast<const WebViewHost*>(owner)->lookUp(path, data, size, mime);
  id headers = msg<id>(cls("NSMutableDictionary"), sel_registerName("dictionaryWithObject:forKey:"),
                       nsString(mime), nsString("Content-Type"));
  int status = found ? 200 : 404;
  if (found) {
    // The part of it that was asked for: how a player jumps to the middle.
    id asked = msg<id>(request, sel_registerName("valueForHTTPHeaderField:"), nsString("Range"));
    const UiRange part = uiRangeFor(asked ? fromNsString(asked) : std::string(), size);
    status = part.status;
    data += part.from;
    size = part.length;
    const auto say = [&](const char* name, const std::string& value) {
      msg<void>(headers, sel_registerName("setObject:forKey:"), nsString(value), nsString(name));
    };
    say("Accept-Ranges", "bytes");
    say("Content-Length", std::to_string(size));
    if (!part.contentRange.empty()) say("Content-Range", part.contentRange);
  }
  using NewResponse = id (*)(id, SEL, id, long, id, id);
  id response = reinterpret_cast<NewResponse>(objc_msgSend)(
      msg<id>(cls("NSHTTPURLResponse"), sel_registerName("alloc")),
      sel_registerName("initWithURL:statusCode:HTTPVersion:headerFields:"), url, (long) status,
      nsString("HTTP/1.1"), headers);
  msg<void>(task, sel_registerName("didReceiveResponse:"), response);
  if (response) msg<void>(response, sel_registerName("release"));
  if (found && size > 0) {
    // A copy: the page belongs to an editor that may close while WebKit
    // still holds the data.
    id body = msg<id>(cls("NSData"), sel_registerName("dataWithBytes:length:"), (const void*) data,
                      (unsigned long) size);
    msg<void>(task, sel_registerName("didReceiveData:"), body);
  }
  msg<void>(task, sel_registerName("didFinish"));
}

inline void stopSchemeTask(id, SEL, id, id) {}

/** Command and a key. WebKit gives it to the page and, when the page made
 *  nothing of it, sends the same event round again and answers NO to it: that
 *  is where the host's menu takes it. A menu of standard items sends copy: or
 *  paste: back here. One whose Paste is the DAW's own pasted into the project
 *  what was meant for a preset's name, and Undo undid the project. */
inline BOOL performPageShortcut(id self, SEL selector, id event) {
  using Perform = BOOL (*)(id, SEL, id);
  Method above = class_getInstanceMethod((Class) cls("WKWebView"), selector);
  if (above && reinterpret_cast<Perform>(method_getImplementation(above))(self, selector, event)) return YES;
  void* owner = nullptr;
  object_getInstanceVariable(self, "sonoreOwner", &owner);
  id window = msg<id>(self, sel_registerName("window"));
  if (!owner || !event || !window || !static_cast<WebViewHost*>(owner)->captureKeys ||
      msg<id>(window, sel_registerName("firstResponder")) != self)
    return NO;
  // Shift, Control, Option and Command; Caps Lock is nobody's shortcut.
  constexpr unsigned long kShift = 1ul << 17, kCommand = 1ul << 20, kAll = 0xful << 17;
  const unsigned long held = msg<unsigned long>(event, sel_registerName("modifierFlags")) & kAll;
  // With Command down these are Latin on a Cyrillic or a Greek keyboard too.
  const std::string typed = fromNsString(msg<id>(event, sel_registerName("characters")));
  const char key = typed.size() == 1 ? (char) (typed[0] | 0x20) : '\0';
  if (key == 'z' && (held == kCommand || held == (kCommand | kShift))) {
    id undo = undoManagerOfPage(self, nullptr);
    const bool back = held == kCommand;
    if (undo && msg<BOOL>(undo, sel_registerName(back ? "canUndo" : "canRedo")))
      msg<void>(undo, sel_registerName(back ? "undo" : "redo"));
    return YES; // with nothing to undo here, it is still not the project's turn
  }
  if (held != kCommand) return NO;
  const char* action = key == 'c' ? "copy:" : key == 'x' ? "cut:" : key == 'v' ? "paste:" : key == 'a' ? "selectAll:"
                                                                                                         : nullptr;
  if (!action || !msg<BOOL>(self, sel_registerName("respondsToSelector:"), sel_registerName(action))) return NO;
  msg<void>(self, sel_registerName(action), (id) nullptr);
  return YES;
}

inline id undoManagerOfPage(id self, SEL) {
  void* own = nullptr;
  object_getInstanceVariable(self, "sonoreUndo", &own);
  if (own) return (id) own;
  const SEL selector = sel_registerName("undoManager");
  using Get = id (*)(id, SEL);
  Method above = class_getInstanceMethod((Class) cls("WKWebView"), selector);
  return above ? reinterpret_cast<Get>(method_getImplementation(above))(self, selector) : nullptr;
}

inline BOOL performDrop(id self, SEL selector, id sender) {
  void* owner = nullptr;
  object_getInstanceVariable(self, "sonoreOwner", &owner);
  if (owner && sender) {
    // The type every source still gives its paths under, as plain strings.
    std::vector<std::string> paths;
    id board = msg<id>(sender, sel_registerName("draggingPasteboard"));
    id list = board ? msg<id>(board, sel_registerName("propertyListForType:"), nsString("NSFilenamesPboardType"))
                    : nullptr;
    const unsigned long count = list ? msg<unsigned long>(list, sel_registerName("count")) : 0;
    for (unsigned long i = 0; i < count; ++i)
      paths.push_back(fromNsString(msg<id>(list, sel_registerName("objectAtIndex:"), i)));
    static_cast<WebViewHost*>(owner)->filesDropped(std::move(paths));
  }
  // WebKit's own, which tells the page.
  using Perform = BOOL (*)(id, SEL, id);
  Method above = class_getInstanceMethod((Class) cls("WKWebView"), selector);
  return above ? reinterpret_cast<Perform>(method_getImplementation(above))(self, selector, sender) : NO;
}

} // namespace cocoa
} // namespace sonore

#endif // __APPLE__
