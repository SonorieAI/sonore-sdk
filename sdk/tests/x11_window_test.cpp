// SPDX-License-Identifier: Apache-2.0
// The X11 window, driven against a real X server.
//
// The mirror of native_window_test.cpp, and it exists for the same reason: a
// window is the one piece of the native UI stack that cannot be checked by
// arithmetic. It needs a display, a real window, and a server actually
// delivering input.
//
// Input is synthesised with XSendEvent rather than XTEST, so this needs no
// extension and no pointer to move: the events are constructed exactly as the
// server would deliver them and posted to our own window. What is being checked
// is the SDK's translation of X events into MouseEvents, not the server's
// ability to generate them.
//
// It skips loudly rather than failing where there is no display. A machine with
// no X server is a legitimate place to build a plugin, and a test that failed
// there would fail on every headless runner and teach people to ignore it.
#include <sonore/gfx/external_drag.h>
#include <sonore/gfx/native_editor.h>
#include <sonore/gfx/popup.h>
#include <sonore/gfx/text_editor.h>
#include <sonore/gfx/system_font.h>
#include <sonore/gfx/widgets.h>
#include <sonore/gfx/window_x11.h>

#include <cmath>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(SONORE_X11_HEADERS)
int main() {
  std::printf("── x11 window ──\n");
  std::printf("  ---- SKIPPED: built without <X11/Xlib.h>, so there is no peer to test ----\n");
  return 0;
}
#else

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <poll.h>
#include <unistd.h>

#include <string>
#include <thread>

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

using namespace sonore::gfx;

/** A pointer event, constructed as the server would and posted to `window`.
 *
 *  `sendEvent` is set on anything XSendEvent delivers, and a real toolkit is
 *  entitled to ignore such events for security. This SDK does not filter on it
 *  -- a plugin is not a login screen -- which is what makes this test possible
 *  at all, and is worth knowing rather than discovering. */
static void postButton(::Display* d, Window w, int type, unsigned button, int x, int y,
                       unsigned state, Time when) {
  XEvent e{};
  e.type = type;
  e.xbutton.display = d;
  e.xbutton.window = w;
  e.xbutton.root = DefaultRootWindow(d);
  // 0 rather than X11's None: window_x11.h puts that macro away when it is
  // finished with it, precisely so the rest of a plugin can have identifiers
  // called None. See the note at the bottom of that header.
  e.xbutton.subwindow = 0;
  e.xbutton.time = when;
  e.xbutton.x = x;
  e.xbutton.y = y;
  e.xbutton.x_root = x;
  e.xbutton.y_root = y;
  e.xbutton.state = state;
  e.xbutton.button = button;
  e.xbutton.same_screen = 1;
  e.xbutton.send_event = 1;
  XSendEvent(d, w, 0, type == ButtonPress ? ButtonPressMask : ButtonReleaseMask, &e);
}

static void postMotion(::Display* d, Window w, int x, int y, unsigned state, Time when) {
  XEvent e{};
  e.type = MotionNotify;
  e.xmotion.display = d;
  e.xmotion.window = w;
  e.xmotion.root = DefaultRootWindow(d);
  e.xmotion.subwindow = 0;
  e.xmotion.time = when;
  e.xmotion.x = x;
  e.xmotion.y = y;
  e.xmotion.x_root = x;
  e.xmotion.y_root = y;
  e.xmotion.state = state;
  e.xmotion.is_hint = 0; // NotifyNormal
  e.xmotion.same_screen = 1;
  e.xmotion.send_event = 1;
  XSendEvent(d, w, 0, PointerMotionMask, &e);
}

/** Takes WAVs, decided the way a plugin would: by looking at the names. */
struct WavTarget : Component {
  int asked = 0, askedBlind = 0, enters = 0, exits = 0, drops = 0;
  std::vector<std::string> got;

  void forget() {
    asked = askedBlind = enters = exits = drops = 0;
    got.clear();
  }
  bool isInterestedInFileDrag(const std::vector<std::string>& files) override {
    ++asked;
    if (files.empty()) ++askedBlind;
    for (const std::string& f : files)
      if (f.size() > 4 && f.compare(f.size() - 4, 4, ".wav") == 0) return true;
    return false;
  }
  void fileDragEnter(const std::vector<std::string>&, Point) override { ++enters; }
  void fileDragExit() override { ++exits; }
  void filesDropped(const std::vector<std::string>& files, Point) override {
    ++drops;
    got = files;
  }
};

/**
 * The other half of a drag: a file manager, speaking XDND version 5.
 *
 * On its own connection and its own window, because that is what makes it a
 * test: every message and the file list itself go through the server, as they
 * do between two programs.
 */
struct FileManager {
  std::vector<std::pair<std::string, std::string>> also; // its other types
  ::Display* d;
  Window target, window;
  std::string list;
  int statuses = 0, finishes = 0, served = 0;
  bool willTake = false, took = false;
  Atom selection, uriList;

  FileManager(::Display* display, Window to, std::string files)
      : d(display), target(to), list(std::move(files)) {
    window = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 8, 8, 0, 0, 0);
    selection = atom("XdndSelection");
    uriList = atom("text/uri-list");
    XSetSelectionOwner(d, selection, window, CurrentTime);
  }
  Atom atom(const char* name) const { return XInternAtom(d, name, 0); }

  void send(const char* type, long l1, long l2, long l3, long l4) const {
    XEvent e{};
    e.type = ClientMessage;
    e.xclient.display = d;
    e.xclient.window = target;
    e.xclient.message_type = atom(type);
    e.xclient.format = 32;
    const long data[5] = {(long) window, l1, l2, l3, l4};
    for (int i = 0; i < 5; ++i) e.xclient.data.l[i] = data[i];
    XSendEvent(d, target, 0, 0, &e);
    XFlush(d);
  }
  void enter() const { send("XdndEnter", 5L << 24, (long) uriList, 0, 0); }
  /** Everything it has, in the property a source with more than three uses. */
  void enterWithAll() const {
    std::vector<Atom> all;
    if (!list.empty()) all.push_back(uriList);
    for (const auto& a : also) all.push_back(atom(a.first.c_str()));
    XChangeProperty(d, window, atom("XdndTypeList"), XA_ATOM, 32, PropModeReplace, (const unsigned char*) all.data(),
                    (int) all.size());
    send("XdndEnter", (5L << 24) | 1, 0, 0, 0);
  }
  void moveTo(int x, int y) const {
    int rx = 0, ry = 0;
    Window child = 0;
    XTranslateCoordinates(d, target, DefaultRootWindow(d), x, y, &rx, &ry, &child);
    send("XdndPosition", 0, ((long) rx << 16) | ry, CurrentTime, (long) atom("XdndActionCopy"));
  }
  void leave() const { send("XdndLeave", 0, 0, 0, 0); }
  void drop() const { send("XdndDrop", 0, CurrentTime, 0, 0); }

  /** Answers whatever has arrived. */
  void answer() {
    while (XPending(d) > 0) {
      XEvent e;
      XNextEvent(d, &e);
      if (e.type == SelectionRequest) {
        const XSelectionRequestEvent& r = e.xselectionrequest;
        XEvent reply{};
        reply.type = SelectionNotify;
        reply.xselection.requestor = r.requestor;
        reply.xselection.selection = r.selection;
        reply.xselection.target = r.target;
        reply.xselection.time = r.time;
        if (r.selection == selection && r.target == uriList && !list.empty()) {
          XChangeProperty(d, r.requestor, r.property, r.target, 8, PropModeReplace,
                          (const unsigned char*) list.data(), (int) list.size());
          reply.xselection.property = r.property;
          ++served;
        }
        for (const auto& a : also)
          if (r.selection == selection && r.target == atom(a.first.c_str())) {
            XChangeProperty(d, r.requestor, r.property, r.target, 8, PropModeReplace,
                            (const unsigned char*) a.second.data(), (int) a.second.size());
            reply.xselection.property = r.property;
            ++served;
          }
        XSendEvent(d, r.requestor, 0, 0, &reply);
      } else if (e.type == ClientMessage && e.xclient.message_type == atom("XdndStatus")) {
        ++statuses;
        willTake = (e.xclient.data.l[1] & 1) != 0;
      } else if (e.type == ClientMessage && e.xclient.message_type == atom("XdndFinished")) {
        ++finishes;
        took = (e.xclient.data.l[1] & 1) != 0;
      }
    }
    XFlush(d);
  }
};

// â”€â”€ The clipboard, with more than one window about â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

/** Another program with something copied, that answers when it is asked to. */
struct OtherProgram {
  OtherProgram() : display(XOpenDisplay(nullptr)) {
    window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0, 1, 1, 0, 0, 0);
    clipboard = XInternAtom(display, "CLIPBOARD", 0);
    utf8 = XInternAtom(display, "UTF8_STRING", 0);
  }
  ~OtherProgram() { XCloseDisplay(display); }
  void copies() {
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    XSync(display, 0);
  }
  /** From another thread than the one that waits for it, as a program would. */
  void answers(const std::string& text, Atom type, int delayMs = 0) {
    XEvent e{};
    for (int i = 0; i < 500; ++i) {
      if (XCheckTypedWindowEvent(display, window, SelectionRequest, &e)) break;
      usleep(1000);
    }
    if (e.type != SelectionRequest) return;
    usleep((useconds_t) delayMs * 1000);
    const XSelectionRequestEvent& r = e.xselectionrequest;
    if (type == utf8) {
      XChangeProperty(display, r.requestor, r.property, type, 8, PropModeReplace,
                      (const unsigned char*) text.data(), (int) text.size());
    } else {
      const long size = (long) text.size();
      XChangeProperty(display, r.requestor, r.property, type, 32, PropModeReplace,
                      (const unsigned char*) &size, 1);
    }
    XEvent reply{};
    reply.xselection.type = SelectionNotify;
    reply.xselection.requestor = r.requestor;
    reply.xselection.selection = r.selection;
    reply.xselection.target = r.target;
    reply.xselection.property = r.property;
    reply.xselection.time = r.time;
    XSendEvent(display, r.requestor, 0, 0, &reply);
    XFlush(display);
  }
  /** The way of an owner with a great deal of text: how much there is, then a
   *  piece whenever the last has been taken, then an empty one. */
  void answersInPieces(const std::string& text, size_t piece, bool stops = false) {
    XEvent e{};
    for (int i = 0; i < 500; ++i) {
      if (XCheckTypedWindowEvent(display, window, SelectionRequest, &e)) break;
      usleep(1000);
    }
    if (e.type != SelectionRequest) return;
    const XSelectionRequestEvent r = e.xselectionrequest;
    XSelectInput(display, r.requestor, PropertyChangeMask);
    XSync(display, True); // what it took the last time is not news
    const long size = (long) text.size();
    XChangeProperty(display, r.requestor, r.property, XInternAtom(display, "INCR", 0), 32, PropModeReplace,
                    (const unsigned char*) &size, 1);
    XEvent reply{};
    reply.xselection.type = SelectionNotify;
    reply.xselection.requestor = r.requestor;
    reply.xselection.selection = r.selection;
    reply.xselection.target = r.target;
    reply.xselection.property = r.property;
    XSendEvent(display, r.requestor, 0, 0, &reply);
    XFlush(display);
    for (size_t at = 0;; at += piece) {
      bool taken = false;
      for (int i = 0; i < 1000 && !taken; ++i) {
        while (XPending(display) > 0) {
          XNextEvent(display, &e);
          if (e.type == PropertyNotify && e.xproperty.atom == r.property && e.xproperty.state == PropertyDelete)
            taken = true;
        }
        if (!taken) usleep(500);
      }
      if (!taken || (stops && at > 0)) return;
      const size_t n = at < text.size() ? std::min(piece, text.size() - at) : 0;
      XChangeProperty(display, r.requestor, r.property, utf8, 8, PropModeReplace,
                      (const unsigned char*) text.data() + (n ? at : 0), (int) n);
      XFlush(display);
      if (n == 0) return;
    }
  }
  ::Display* display;
  Window window;
  Atom clipboard, utf8;
};

/** A host whose own window can be seen through, which has another depth. */
static void testInsideASeeThroughHost(::Display* poster) {
  std::printf("\n-- inside a see-through window --\n");
  XVisualInfo argb{};
  if (!XMatchVisualInfo(poster, DefaultScreen(poster), 32, TrueColor, &argb)) {
    std::printf("  ---- skipped: no 32-bit visual here ----\n");
    return;
  }
  XSetWindowAttributes attrs{};
  attrs.colormap = XCreateColormap(poster, DefaultRootWindow(poster), argb.visual, AllocNone);
  const Window host = XCreateWindow(poster, DefaultRootWindow(poster), 0, 0, 200, 100, 0, 32, InputOutput,
                                    argb.visual, CWColormap | CWBorderPixel | CWBackPixel, &attrs);
  XMapWindow(poster, host);
  XSync(poster, 0);
  Component page;
  Button button("Bypass");
  button.setBounds({10.0f, 10.0f, 80.0f, 28.0f});
  page.addChild(&button);
  NativeWindowX11 editor;
  check(editor.open((void*) (uintptr_t) host, page, 200, 100), "the editor opens in it");
  XWindowAttributes got{};
  if (editor.isOpen()) {
    XGetWindowAttributes(poster, (Window) (uintptr_t) editor.handle(), &got);
    check(got.map_state == IsViewable && got.width == 200, "and is on the screen");
  }
  editor.close();
  page.removeChild(&button);
  XDestroyWindow(poster, host);
  XFreeColormap(poster, attrs.colormap);
  XSync(poster, 0);
}

static void testClipboardWindows(::Display* poster) {
  std::printf("\n-- the clipboard, with more than one window about --\n");
  OtherProgram other;
  const auto owner = [&] { return XGetSelectionOwner(poster, other.clipboard); };
  const auto idOf = [](NativeWindowX11& w) { return (Window) (uintptr_t) w.handle(); };

  Component page, page2, tip;
  TextEditor field;
  field.setBounds({10.0f, 10.0f, 200.0f, 24.0f});
  page.addChild(&field);
  NativeWindowX11 editor;
  check(editor.open(nullptr, page, 240, 60), "an editor is open");
  {
    TooltipWindow hint;
    check(hint.show(tip, 300, 300, 80, 20), "a tooltip comes");
  }
  Clipboard::setText("after the tooltip");
  check(owner() == idOf(editor), "and once it has gone what is copied still reaches the desktop");

  std::string got;
  other.copies();
  {
    std::thread them([&] { other.answers("theirs", other.utf8); });
    check(Clipboard::getText(&got) && got == "theirs", "and what others copied is what is pasted");
    them.join();
  }

  {
    NativeWindowX11 second;
    check(second.open(nullptr, page2, 100, 60), "a second editor opens");
    editor.setClipboardText("from the first");
    check(second.getClipboardText(&got) && got == "from the first",
          "and can paste what the first has, which is on the same thread and cannot be waited for");
    second.setClipboardText("from the second");
  }
  check(owner() == idOf(editor), "what a closed one had copied stays on the clipboard");
  check(Clipboard::getText(&got) && got == "from the second", "and is what it was");

  // Typed on while a slow program is still answering.
  editor.router()->setFocus(&field);
  field.setText("");
  other.copies();
  const auto type = [&](KeySym sym) {
    XEvent e{};
    e.xkey.type = x11::kKeyPressEvent;
    e.xkey.window = idOf(editor);
    e.xkey.root = DefaultRootWindow(poster);
    e.xkey.time = CurrentTime;
    e.xkey.keycode = XKeysymToKeycode(poster, sym);
    e.xkey.same_screen = 1;
    XSendEvent(poster, idOf(editor), 0, KeyPressMask, &e);
    XSync(poster, 0);
  };
  {
    std::thread them([&] { other.answers("pasted", other.utf8, 60); });
    type(0x078); // x, on the wire before the answer is
    got.clear();
    Clipboard::getText(&got);
    check(got == "pasted" && field.getText().empty(), "a key pressed during a paste waits its turn");
    them.join();
    editor.processEvents();
    check(field.getText() == "x", "and has it");
  }
  other.copies();
  {
    std::thread them([&] { other.answers(std::string(65, 'A'), XInternAtom(other.display, "INCR", 0)); });
    editor.getClipboardText(&got);
    check(got.empty(), "one that says how much there is to come has not said what");
    them.join();
  }
  std::string much;
  while (much.size() < 700000) much += "caf\xC3\xA9 " + std::to_string(much.size()) + "\n";
  {
    std::thread them([&] { other.answers(much, other.utf8); });
    check(editor.getClipboardText(&got) && got == much, "700 KB is pasted whole");
    them.join();
  }
  {
    std::thread them([&] { other.answersInPieces(much, 65537); });
    check(editor.getClipboardText(&got) && got == much, "and in pieces, which cut a letter in two");
    them.join();
  }
  {
    std::thread them([&] { other.answersInPieces(much, 65537, true); });
    check(!editor.getClipboardText(&got) && got.empty(), "and not the half of it, from one that stops");
    them.join();
  }
  editor.close();
  check(*Clipboard::getter() == nullptr, "with no window left there is nobody to ask");
  page.removeChild(&field);
}

// â”€â”€ A menu opened with the button still down â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€â”€

static void testPopupTakesTheMouse(::Display* poster) {
  std::printf("\n-- a menu opened with the button still down --\n");
  // Which is a grab, and the server gives nobody another. A right click opens
  // its menu that way every time.
  Window pressed = XCreateSimpleWindow(poster, DefaultRootWindow(poster), 0, 0, 20, 20, 0, 0, 0);
  XMapWindow(poster, pressed);
  XSync(poster, 0);
  const auto grab = [&] {
    return XGrabPointer(poster, pressed, 0, ButtonPressMask, GrabModeAsync, GrabModeAsync, 0, 0,
                        CurrentTime);
  };
  int took = grab();
  for (int i = 0; i < 50 && took == GrabNotViewable; ++i) {
    usleep(5000);
    took = grab();
  }
  check(took == GrabSuccess, "a button is held");
  PopupMenu menu;
  menu.addItem(1, "One");
  PopupWindow popup;
  check(popup.show(menu, sonore::gfx::Font(), 100.0f, 100.0f, 20.0f, 0.0f, 0.0f, [](int) {}), "a menu opens");
  popup.tick();
  check(popup.isOpen() && grab() == GrabSuccess, "and does not take the mouse from under it");
  XUngrabPointer(poster, CurrentTime);
  XSync(poster, 0);
  popup.tick();
  check(grab() == AlreadyGrabbed, "but has it once the button is up, to hear a click outside");
  popup.close();
  check(grab() == GrabSuccess, "and lets go of it");
  XUngrabPointer(poster, CurrentTime);

  // The screens have changed since the editor opened: the list is still one
  // small one, and the control is on none of it.
  sonore::gfx::Display before;
  before.bounds = before.workArea = Rect(0.0f, 0.0f, 200.0f, 150.0f);
  before.isMain = true;
  Displays::set({before});
  const int x = DisplayWidth(poster, DefaultScreen(poster)) / 2, y = DisplayHeight(poster, DefaultScreen(poster)) / 2;
  popup.show(menu, sonore::gfx::Font(), (float) x, (float) y, 20.0f, 0.0f, 0.0f, [](int) {});
  XWindowAttributes at{};
  if (popup.isOpen()) XGetWindowAttributes(poster, (Window) (uintptr_t) popup.handle(), &at);
  char msg[160];
  std::snprintf(msg, sizeof(msg), "the first menu after the screens change opens under its control, at %d,%d for %d,%d",
                at.x, at.y, x, y + 20);
  check(popup.isOpen() && at.x == x && at.y == y + 20, msg);
  popup.close();
  XDestroyWindow(poster, pressed);
  XSync(poster, 0);
}

// ── Text dropped on it ───────────────────────────────────────────────────────

/** Takes any text but "no". */
struct NoteTarget : Component, TextDragAndDropTarget {
  int enters = 0, exits = 0, drops = 0;
  std::string got;
  std::function<void()> onDrop;
  void forget() {
    enters = exits = drops = 0;
    got.clear();
  }
  TextDragAndDropTarget* asTextDragAndDropTarget() override { return this; }
  bool isInterestedInTextDrag(const std::string& text) override { return text != "no"; }
  void textDragEnter(const std::string&, Point) override { ++enters; }
  void textDragExit(const std::string&) override { ++exits; }
  void textDropped(const std::string& text, Point) override {
    ++drops;
    got = text;
    if (onDrop) onDrop();
  }
};

static void testTextDrop(::Display* poster) {
  std::printf("\n-- text dropped on it --\n");
  Component page;
  NoteTarget note;
  WavTarget wavs;
  note.setBounds({0.0f, 0.0f, 100.0f, 100.0f});
  wavs.setBounds({100.0f, 0.0f, 100.0f, 100.0f});
  page.addChild(&note);
  page.addChild(&wavs);
  std::unique_ptr<NativeWindowX11> window(new NativeWindowX11());
  check(window->open(nullptr, page, 200, 100), "a window with a note in it");
  const Window id = (Window) (uintptr_t) window->handle();
  const auto settle = [&](FileManager& from) {
    for (int i = 0; i < 25; ++i) {
      if (window) window->processEvents();
      from.answer();
      usleep(1000);
    }
  };
  {
    FileManager from(poster, id, "");
    from.also = {{"text/html", "<b>C# minor</b>"}, {"text/plain", "C# minor"}, {"UTF8_STRING", "C\xE2\x99\xAF minor"},
                 {"STRING", "C# minor"}};
    from.enterWithAll();
    from.moveTo(50, 50);
    settle(from);
    check(from.willTake && note.enters == 1, "text is welcome over a target for it");
    from.moveTo(150, 50);
    settle(from);
    check(!from.willTake && note.exits == 1 && wavs.asked == 0, "and not over one for files");
    from.moveTo(50, 50);
    from.drop();
    settle(from);
    check(note.drops == 1 && note.got == "C\xE2\x99\xAF minor" && note.enters == note.exits,
          "let go it is there, in UTF-8, the best of the kinds it came in");
    check(from.finishes == 1 && from.took && from.served == 1, "and the program is told it was taken");
    XDestroyWindow(poster, from.window);
  }
  {
    note.forget();
    FileManager from(poster, id, "https://example.com/loop\r\n");
    from.also = {{"text/plain", std::string("https://example.com/loop\0", 25)}};
    from.enterWithAll();
    from.moveTo(50, 50);
    settle(from);
    from.drop();
    settle(from);
    check(note.drops == 1 && note.got == "https://example.com/loop", "a link out of a browser comes as its text");
    XDestroyWindow(poster, from.window);
  }
  {
    note.forget();
    FileManager from(poster, id, "file:///a.wav\r\n");
    from.also = {{"text/plain", "/a.wav"}};
    from.enterWithAll();
    from.moveTo(150, 50);
    settle(from);
    check(from.willTake, "files that are text too are files");
    from.leave();
    settle(from);
    XDestroyWindow(poster, from.window);
  }
  {
    note.forget();
    FileManager from(poster, id, "");
    from.also = {{"UTF8_STRING", "no"}};
    from.enterWithAll();
    from.moveTo(50, 50);
    settle(from);
    check(from.statuses == 1 && !from.willTake && note.enters == 0, "text the target does not want is refused");
    from.leave();
    from.also = {{"UTF8_STRING", "yes"}};
    from.enterWithAll();
    from.moveTo(50, 50);
    settle(from);
    from.leave();
    settle(from);
    check(note.enters == 1 && note.exits == 1 && note.drops == 0, "a drag that leaves leaves nothing lit");
    note.onDrop = [&] { window.reset(); };
    from.enterWithAll();
    from.moveTo(50, 50);
    settle(from);
    from.drop();
    settle(from);
    check(note.drops == 1 && !window, "a drop may close the window");
    XDestroyWindow(poster, from.window);
  }
}

// ── A drag that begins in the window ─────────────────────────────────────────

/** Something to drag: files, or text. */
struct DragClip : Component {
  std::vector<std::string> files;
  std::string text;
  int calls = 0, ups = 0;
  bool began = false, taken = false;
  std::function<void()> onFinished;

  void forget() {
    calls = ups = 0;
    began = taken = false;
  }
  void mouseDrag(const MouseEvent&) override {
    if (calls > 0 || began) return;
    const auto finished = [this](bool t) {
      ++calls;
      taken = t;
      if (onFinished) onFinished();
    };
    began = text.empty() ? performExternalDragDropOfFiles(files, finished)
                         : performExternalDragDropOfText(text, finished);
  }
  void mouseUp(const MouseEvent&) override { ++ups; }
};

/** The program it is dropped on, on a connection of its own. `proxied`: one
 *  whose window has another answer for it, as some desktops do. */
struct DropProgram {
  ::Display* d = XOpenDisplay(nullptr);
  Window window = 0, proxy = 0, source = 0;
  bool wants = true, silent = false;
  std::string type = "text/uri-list";
  int enters = 0, positions = 0, leaves = 0, drops = 0, unanswered = 0, early = 0, lastX = 0, lastY = 0;
  std::vector<std::string> offered;
  std::string got;

  explicit DropProgram(int x, bool proxied = false) {
    XSetWindowAttributes a{};
    a.override_redirect = 1;
    window = XCreateWindow(d, DefaultRootWindow(d), x, 300, 100, 100, 0, 0 /*CopyFromParent*/, InputOutput,
                           nullptr /*CopyFromParent*/, CWOverrideRedirect, &a);
    if (proxied) {
      proxy = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
      set(window, "XdndProxy", XA_WINDOW, proxy);
      set(proxy, "XdndProxy", XA_WINDOW, proxy);
    }
    set(proxied ? proxy : window, "XdndAware", XA_ATOM, 5);
    XMapRaised(d, window);
    XSync(d, 0);
  }
  ~DropProgram() { quit(); }
  void quit() {
    if (d) XCloseDisplay(d);
    d = nullptr;
  }
  Atom atom(const char* name) const { return XInternAtom(d, name, 0); }
  void set(Window w, const char* name, Atom type_, unsigned long value) {
    XChangeProperty(d, w, atom(name), type_, 32, PropModeReplace, (const unsigned char*) &value, 1);
  }
  void say(const char* what, long l1, long l4) {
    XEvent e{};
    e.type = ClientMessage;
    e.xclient.display = d;
    e.xclient.window = source;
    e.xclient.message_type = atom(what);
    e.xclient.format = 32;
    e.xclient.data.l[0] = (long) window;
    e.xclient.data.l[1] = l1;
    // Where Finished says what was done, and Status says it last.
    e.xclient.data.l[std::strcmp(what, "XdndFinished") == 0 ? 2 : 4] = l4;
    XSendEvent(d, source, 0, 0, &e);
  }
  void answer() {
    while (d && XPending(d) > 0) {
      XEvent e;
      XNextEvent(d, &e);
      if (e.type == ClientMessage) {
        const long* l = e.xclient.data.l;
        const Atom what = e.xclient.message_type;
        if (e.xclient.window != window) continue;
        if (what == atom("XdndEnter")) {
          ++enters;
          source = (Window) l[0];
          offered.clear();
          for (int i = 2; i <= 4; ++i)
            if (l[i]) {
              char* name = XGetAtomName(d, (Atom) l[i]);
              offered.push_back(name);
              XFree(name);
            }
        } else if (what == atom("XdndPosition")) {
          ++positions;
          if (unanswered > 0) ++early;
          lastX = (int) ((unsigned long) l[2] >> 16);
          lastY = (int) (l[2] & 0xffff);
          if (silent) ++unanswered;
          else say("XdndStatus", wants ? 1 : 0, wants ? (long) atom("XdndActionCopy") : 0);
        } else if (what == atom("XdndLeave")) {
          ++leaves;
        } else if (what == atom("XdndDrop")) {
          ++drops;
          XConvertSelection(d, atom("XdndSelection"), atom(type.c_str()), atom("GOT"), window, (Time) l[2]);
        }
      } else if (e.type == SelectionNotify) {
        Atom t = 0;
        int format = 0;
        unsigned long count = 0, left = 0;
        unsigned char* data = nullptr;
        if (e.xselection.property &&
            XGetWindowProperty(d, window, e.xselection.property, 0, 65536, 1, 0, &t, &format, &count, &left,
                               &data) == 0 &&
            data) {
          got.assign((const char*) data, count);
          XFree(data);
        }
        say("XdndFinished", 1, (long) atom("XdndActionCopy"));
      }
    }
    if (d) XFlush(d);
  }
};

/** A drag inside the window that becomes one out of it. */
struct ClipOutOfTheList : DragClip {
  void mouseDrag(const MouseEvent& e) override {
    MouseRouter* r = routerFor(this);
    if (r && !r->isDragging() && !began) r->startDrag("clip", this, e.rootPosition);
    else DragClip::mouseDrag(e);
  }
};
struct ListRow : Component {
  int exits = 0, drops = 0;
  bool isInterestedInDrag(const DragSource&) override { return true; }
  void itemDragExit(const DragSource&) override { ++exits; }
  void itemDropped(const DragSource&, Point) override { ++drops; }
};

/**
 * The pointer is the server's own once the drag has it: it is warped, and the
 * server says so to whoever holds it. The press, the first move and the release
 * are posted, as everywhere here.
 */
static void testDragOut(::Display* poster) {
  std::printf("\n-- files and text dragged out --\n");
  // Named for this process: another copy of the test takes its own away.
  const std::string own = "/tmp/sonore drag " + std::to_string((long) getpid());
  const std::string one = own + " \xE2\x99\xAB 100%.mid", two = own + " 2.wav";
  for (const std::string& path : {one, two})
    if (std::FILE* f = std::fopen(path.c_str(), "wb")) std::fclose(f);

  Component page;
  DragClip clip;
  clip.files = {one, two};
  clip.setBounds({10.0f, 10.0f, 60.0f, 60.0f});
  WavTarget into;
  into.setBounds({100.0f, 0.0f, 100.0f, 100.0f});
  page.addChild(&clip);
  page.addChild(&into);
  std::unique_ptr<NativeWindowX11> window(new NativeWindowX11());
  check(window->open(nullptr, page, 200, 100), "a window with a clip in it");
  const Window id = (Window) (uintptr_t) window->handle();
  XMoveWindow(poster, id, 0, 0);
  XSync(poster, 0);

  DropProgram* program = nullptr;
  const auto pump = [&](int rounds = 25) {
    XSync(poster, 0);
    for (int i = 0; i < rounds; ++i) {
      if (window) window->processEvents();
      if (program) program->answer();
      usleep(1000);
    }
  };
  const auto begin = [&] {
    clip.forget();
    postButton(poster, id, ButtonPress, Button1, 30, 30, 0, CurrentTime);
    postMotion(poster, id, 40, 40, Button1Mask, CurrentTime);
    pump();
  };
  const auto carry = [&](int x, int y) {
    XWarpPointer(poster, 0, DefaultRootWindow(poster), 0, 0, 0, 0, x, y);
    pump();
  };
  const auto release = [&](int rounds = 25) {
    postButton(poster, id, ButtonRelease, Button1, 0, 0, Button1Mask, CurrentTime);
    pump(rounds);
  };

  {
    DropProgram host(300);
    program = &host;
    begin();
    check(clip.began && clip.calls == 0, "a drag begins, and nothing is said until it ends");
    check(clip.ups == 1, "the component's own gesture is over, once");
    carry(320, 320);
    carry(340, 330);
    check(host.enters == 1 && host.positions >= 2 && host.lastX == 340 && host.lastY == 330,
          "the program under the pointer is told, and where it is on the desktop");
    check(host.offered == std::vector<std::string>{"text/uri-list"}, "and what is offered");
    release();
    check(host.drops == 1 && host.leaves == 0, "let go, it is dropped there");
    check(detail::filePathsFromUriList(host.got.data(), host.got.size()) == clip.files,
          "both files by their whole names, one with a note and a percent sign in it");
    check(clip.calls == 1 && clip.taken && clip.ups == 1, "and it was taken, said once");
    program = nullptr;
  }
  {
    DropProgram host(300, true);
    host.type = "UTF8_STRING";
    program = &host;
    clip.text = "C\xE2\x99\xAF minor";
    begin();
    carry(320, 320);
    release();
    check(host.got == clip.text && clip.taken, "text, to a program that has another window answer for it");
    check(host.offered.size() == 3 && host.offered[0] == "UTF8_STRING", "offered as text, three ways");
    clip.text.clear();
    program = nullptr;
  }
  {
    DropProgram host(300);
    host.wants = false;
    program = &host;
    begin();
    carry(320, 320);
    release();
    check(host.drops == 0 && host.leaves == 1 && clip.calls == 1 && !clip.taken,
          "one that does not want it is not given it");
    host.wants = true;
    begin();
    carry(320, 320);
    carry(600, 500);
    check(host.leaves == 2, "one the pointer has left is told");
    release();
    check(clip.calls == 1 && !clip.taken && host.drops == 0, "and over nothing it is not taken");

    begin();
    carry(320, 320);
    XEvent key{};
    key.xkey.type = x11::kKeyPressEvent;
    key.xkey.window = id;
    key.xkey.root = DefaultRootWindow(poster);
    key.xkey.keycode = XKeysymToKeycode(poster, 0xff1b);
    key.xkey.same_screen = 1;
    XSendEvent(poster, id, 0, KeyPressMask, &key);
    pump();
    check(clip.calls == 1 && !clip.taken && host.leaves == 3, "Escape ends it");
    release();
    check(host.drops == 0 && clip.calls == 1, "and the button coming up after that does nothing");
    program = nullptr;
  }
  {
    DropProgram host(300);
    host.silent = true;
    program = &host;
    begin();
    carry(320, 320);
    carry(330, 330);
    carry(340, 340);
    check(host.positions == 1 && host.early == 0, "one that has not answered is not asked again");
    host.say("XdndStatus", 1, (long) host.atom("XdndActionCopy"));
    host.unanswered = 0;
    pump();
    check(host.positions == 2 && host.lastX == 340, "and then only about the last place");
    release();
    check(host.drops == 0 && clip.calls == 0, "let go before it answers, the drop waits");
    host.say("XdndStatus", 1, (long) host.atom("XdndActionCopy"));
    pump();
    check(host.drops == 1 && clip.taken, "and follows the answer");

    begin();
    carry(320, 320);
    release();
    host.quit();
    program = nullptr;
    pump(2200);
    check(clip.calls == 1 && !clip.taken, "one that quits without a word is not waited for long");
  }
  {
    into.forget();
    begin();
    carry(150, 50);
    release();
    check(into.drops == 1 && into.got == clip.files && clip.taken, "into the window it came from");
  }
  {
    clip.forget();
    postMotion(poster, id, 40, 40, 0, CurrentTime);
    pump();
    check(!performExternalDragDropOfFiles(clip.files), "with no button down there is no drag");
    clip.files = {one, "/tmp/sonore is not here.wav"};
    begin();
    check(!clip.began && clip.calls == 0, "nor of a file that is not there");
    release();
    clip.files = {one, two};
  }
  {
    // Its row in the list was under the pointer when it left.
    ClipOutOfTheList listed;
    listed.files = {one};
    ListRow row;
    listed.setBounds({10.0f, 10.0f, 60.0f, 60.0f});
    row.setBounds({0.0f, 0.0f, 100.0f, 100.0f});
    page.addChild(&row);
    page.addChild(&listed);
    postButton(poster, id, ButtonPress, Button1, 30, 30, 0, CurrentTime);
    postMotion(poster, id, 40, 40, Button1Mask, CurrentTime);
    postMotion(poster, id, 85, 40, Button1Mask, CurrentTime);
    pump();
    postMotion(poster, id, 90, 40, Button1Mask, CurrentTime);
    pump();
    check(listed.began && row.exits == 1 && row.drops == 0 && listed.ups == 1,
          "a drag inside the window that goes out of it is not dropped where it was");
    release();
    page.removeChild(&listed);
    page.removeChild(&row);
  }
  {
    // A program that asks for a drag's contents when there is no drag.
    Clipboard::setText("private");
    DropProgram host(300);
    host.type = "UTF8_STRING";
    program = &host;
    host.source = id;
    XConvertSelection(host.d, host.atom("XdndSelection"), host.atom("UTF8_STRING"), host.atom("GOT"), host.window,
                      CurrentTime);
    pump();
    check(host.got.empty(), "with no drag, whoever asks for one is not given the clipboard");
    program = nullptr;
  }
  {
    DropProgram host(300);
    program = &host;
    begin();
    carry(320, 320);
    window->close();
    pump();
    check(clip.calls == 1 && !clip.taken && host.leaves == 1, "the window closed, the drag is over");
    program = nullptr;
  }
  {
    check(window->open(nullptr, page, 200, 100), "and opened again");
    const Window again = (Window) (uintptr_t) window->handle();
    DropProgram host(300);
    program = &host;
    clip.forget();
    clip.onFinished = [&] { window.reset(); };
    postButton(poster, again, ButtonPress, Button1, 30, 30, 0, CurrentTime);
    postMotion(poster, again, 40, 40, Button1Mask, CurrentTime);
    pump();
    carry(320, 320);
    postButton(poster, again, ButtonRelease, Button1, 0, 0, Button1Mask, CurrentTime);
    pump();
    check(clip.calls == 1 && clip.taken && !window, "whoever hears that it is over may close the window");
    program = nullptr;
  }
  for (const std::string& path : {one, two}) std::remove(path.c_str());
}

/** Slow to paint, and remembers what the mouse did. */
struct MouseLog : Component {
  int moves = 0, paints = 0;
  Point last;
  std::vector<int> clicks;
  std::vector<std::string> order;
  void paint(Graphics& g) override {
    ++paints;
    usleep(2000);
    g.setColour(Colour{51, 77, 102, 255});
    g.fillRect({0.0f, 0.0f, bounds().w, bounds().h});
  }
  void mouseDown(const MouseEvent& e) override {
    clicks.push_back(e.clickCount);
    order.push_back("down");
  }
  void mouseDrag(const MouseEvent& e) override {
    ++moves;
    last = e.position;
    order.push_back("drag " + std::to_string((int) e.position.x));
    repaint();
  }
  void mouseUp(const MouseEvent&) override { order.push_back("up"); }
};

/** What the server queues that the other systems do not. */
/** Counts a press that ended off the component, which is no click. */
struct HeldPad : Component {
  int downs = 0, ups = 0;
  bool inside = true;
  void mouseDown(const MouseEvent&) override { ++downs; }
  void mouseUp(const MouseEvent& e) override {
    ++ups;
    inside = localBounds().contains(e.position);
  }
};

static void testHiddenWhileHeld(::Display* poster) {
  std::printf("\n-- hidden with the button down --\n");
  HeldPad page;
  page.setBounds({0.0f, 0.0f, 200.0f, 80.0f});
  NativeWindowX11 window;
  if (!window.open(nullptr, page, 200, 80)) {
    check(false, "a window opens");
    return;
  }
  const Window w = (Window) (uintptr_t) window.handle();
  const auto pump = [&] {
    XSync(poster, False);
    for (int i = 0; i < 20; ++i) {
      window.processEvents();
      usleep(1000);
    }
  };
  pump();
  postButton(poster, w, ButtonPress, Button1, 20, 20, 0, 1000);
  pump();
  check(window.lastMousePosition().x == 20.0f && window.lastMousePosition().y == 20.0f,
        "a press with no move before it says where the pointer is");
  window.setVisible(false);
  check(page.downs == 1 && page.ups == 1 && !page.inside, "the press is over, and is not a click");
  window.setVisible(true);
  postButton(poster, w, ButtonRelease, Button1, 20, 20, Button1Mask, 1100);
  pump();
  check(page.ups == 1, "and over once");
  window.close();
}

// What the window hands to XPutImage, and what is left of it for the next time.
static int (*g_putImage)(::Display*, ::Drawable, ::GC, ::XImage*, int, int, int, int, unsigned, unsigned) = nullptr;
static std::vector<PixelRect> g_sent;
static int g_strayPixels = 0;
static constexpr unsigned char kOldPixel = 0x5a;

static int watchedPutImage(::Display* d, ::Drawable to, ::GC gc, ::XImage* image, int sx, int sy, int dx, int dy,
                           unsigned w, unsigned h) {
  g_sent.push_back(PixelRect{sx, sy, (int) w, (int) h});
  for (int y = 0; y < image->height; ++y)
    for (int x = 0; x < image->width; ++x) {
      if (x >= sx && y >= sy && x < sx + (int) w && y < sy + (int) h) continue;
      const char* p = image->data + (size_t) y * (size_t) image->bytes_per_line + (size_t) x * 4u;
      for (int c = 0; c < 4; ++c) g_strayPixels += (unsigned char) p[c] != kOldPixel ? 1 : 0;
    }
  const int answer = g_putImage(d, to, gc, image, sx, sy, dx, dy, w, h);
  std::memset(image->data, kOldPixel, (size_t) image->bytes_per_line * (size_t) image->height);
  return answer;
}

/** Eight meters moving at once cost eight conversions of the whole window. */
static void testSmallRepaints() {
  std::printf("\n-- small rectangles --\n");
  char msg[160];
  Component page;
  Slider a, b;
  a.setBounds({10.0f, 10.0f, 12.0f, 60.0f});
  b.setBounds({150.0f, 30.0f, 12.0f, 60.0f});
  page.addChild(&a);
  page.addChild(&b);
  NativeWindowX11 window;
  check(window.open(nullptr, page, 200, 100), "a window with two meters");
  window.processEvents();
  // The table is one per process and const to everybody else.
  auto& x = const_cast<x11::XlibApi&>(x11::xlib());
  g_putImage = x.XPutImage;
  x.XPutImage = &watchedPutImage;
  page.repaint();
  window.renderIfDirty();
  g_sent.clear();
  g_strayPixels = 0;
  a.repaint();
  b.repaint();
  window.renderIfDirty();
  std::snprintf(msg, sizeof(msg), "both change, and are sent as %d rectangles", (int) g_sent.size());
  check(g_sent.size() == 2, msg);
  std::snprintf(msg, sizeof(msg), "with nothing beside them converted (%d bytes)", g_strayPixels);
  check(g_strayPixels == 0, msg);
  x.XPutImage = g_putImage;
  window.close();
  page.removeChild(&a);
  page.removeChild(&b);
}

static void testMouseQueue(::Display* poster) {
  std::printf("\n-- a mouse that moves faster than the window paints --\n");
  char msg[200];
  MouseLog log;
  log.setBounds({0.0f, 0.0f, 300.0f, 100.0f});
  NativeWindowX11 window;
  if (!window.open(nullptr, log, 300, 100)) {
    check(false, "a window opens");
    return;
  }
  const Window w = (Window) (uintptr_t) window.handle();
  const auto pump = [&] {
    XSync(poster, False);
    for (int i = 0; i < 20; ++i) {
      window.processEvents();
      usleep(1000);
    }
  };
  pump();
  // The queue, and not this loop, is what is measured: all of it is there
  // before the window looks.
  Time t = 50000;
  postButton(poster, w, ButtonPress, Button1, 10, 10, 0, t);
  for (int i = 1; i <= 200; ++i) postMotion(poster, w, 10 + i, 10, Button1Mask, ++t);
  postButton(poster, w, ButtonRelease, Button1, 210, 10, Button1Mask, ++t);
  for (int i = 0; i < 50; ++i) postMotion(poster, w, 210 - i, 20, 0, ++t);
  XSync(poster, False);
  usleep(100000);
  log.paints = 0;
  pump();
  std::snprintf(msg, sizeof(msg), "200 moves that were waiting are a few, and a few paints (%d and %d)", log.moves, log.paints);
  check(log.moves >= 1 && log.moves <= 20 && log.paints <= 25, msg);
  check(log.last.x == 210.0f, "ending where the mouse did");
  check(log.order.size() >= 3 && log.order.front() == "down" && log.order.back() == "up" &&
            log.order[log.order.size() - 2] == "drag 210",
        "between the press and the release, in that order");

  log.clicks.clear();
  t += 5000;
  for (int i = 0; i < 4; ++i) {
    if (i == 3) t += 900;
    postButton(poster, w, ButtonPress, Button1, 40, 40, 0, t += 80);
    postButton(poster, w, ButtonRelease, Button1, 40, 40, Button1Mask, t += 40);
  }
  pump();
  check(log.clicks == std::vector<int>({1, 2, 3, 1}), "clicks in a row are counted to three, and from one again after a wait");
  window.close();

  Component menu;
  menu.setBounds({0.0f, 0.0f, 80.0f, 60.0f});
  NativeWindowX11 popup;
  int dismissed = 0;
  popup.onDismissedOutside = [&] { ++dismissed; };
  if (!popup.openPopup(menu, 100, 100, 80, 60)) {
    check(false, "a menu opens");
    return;
  }
  const Window p = (Window) (uintptr_t) popup.handle();
  const auto pressed = [&](int x, int y) {
    postButton(poster, p, ButtonPress, Button3, x, y, 0, t += 2000);
    XSync(poster, False);
    for (int i = 0; i < 20; ++i) {
      popup.processEvents();
      usleep(1000);
    }
    return dismissed;
  };
  check(pressed(20, 20) == 0, "a right click in a menu leaves it");
  check(pressed(-40, -40) == 1, "and one beside it closes it, as a left one does");
  popup.close();
}

int main() {
  std::printf("── x11 window ──\n");

  if (!x11::xlib().ok) {
    std::printf("  ---- SKIPPED: libX11.so.6 is not on this machine ----\n");
    return 0;
  }
  // The peer opens its own connection; this one is only for posting events and
  // for asking whether there is a server at all.
  ::Display* probe = XOpenDisplay(nullptr);
  if (!probe) {
    std::printf("  ---- SKIPPED: no X display (DISPLAY=%s) ----\n",
                std::getenv("DISPLAY") ? std::getenv("DISPLAY") : "unset");
    return 0;
  }
  // Kept until the end. A server whose last client leaves starts itself afresh, and
  // one in a hundred that knock just then are turned away: the window was, once.

  char msg[240];

  // ── The peer, with a component tree in it ────────────────────────────────
  Component page;
  Slider knob(Slider::Style::Rotary);
  knob.setBounds({20.0f, 20.0f, 80.0f, 80.0f});
  knob.setValue(0.5f, false);
  page.addChild(&knob);

  Button button("Bypass");
  button.setBounds({120.0f, 20.0f, 80.0f, 28.0f});
  button.setToggleable(true);
  page.addChild(&button);

  int clicks = 0, gestures = 0, doubles = 0;
  button.onClick = [&]() { ++clicks; };
  knob.onDragStart = [&]() { ++gestures; };

  NativeWindowX11 window;
  check(window.open(nullptr, page, 240, 140), "a window opens on the X server");
  if (!window.isOpen()) {
    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
    return 1;
  }

  const Window wid = (Window) (uintptr_t) window.handle();
  check(wid != 0, "and has an X window id a host could parent");
  std::snprintf(msg, sizeof(msg), "its connection is file descriptor %d, which a host can poll",
                window.connectionFd());
  check(window.connectionFd() >= 0, msg);

  // A second connection for posting. The peer must not be sharing ours.
  ::Display* poster = XOpenDisplay(nullptr);
  check(poster != nullptr, "the test opened its own connection");
  if (!poster) return 1;

  {
    // As the specification has it, and as a source that checks asks for it.
    Atom type = 0;
    int format = 0;
    unsigned long count = 0, after = 0;
    unsigned char* data = nullptr;
    XGetWindowProperty(poster, wid, XInternAtom(poster, "XdndAware", 0), 0, 1, 0, XA_ATOM, &type, &format, &count,
                       &after, &data);
    check(type == XA_ATOM && format == 32 && count == 1 && data && *(const unsigned long*) data == 5,
          "it says it takes drops, version 5, in a property of the type XDND gives it");
    if (data) XFree(data);
  }

  auto flushAndPump = [&]() {
    XFlush(poster);
    // Several rounds: XSendEvent goes through the server, so there is a real
    // round trip between posting and the peer being able to read it.
    for (int i = 0; i < 40; ++i) {
      window.processEvents();
      usleep(2000);
    }
  };

  // ── It painted ───────────────────────────────────────────────────────────
  int distinct = 0;
  {
    bool seen[64] = {false};
    for (int y = 0; y < window.bitmap().height(); y += 3)
      for (int x = 0; x < window.bitmap().width(); x += 3) {
        const PremulColour c = window.bitmap().pixelAt(x, y);
        const int bucket = ((c.r >> 6) << 4) | ((c.g >> 6) << 2) | (c.b >> 6);
        if (!seen[bucket]) {
          seen[bucket] = true;
          ++distinct;
        }
      }
  }
  std::snprintf(msg, sizeof(msg), "the tree painted into the window (%d distinct colours)",
                distinct);
  check(distinct >= 4, msg);

  testSmallRepaints();
  testMouseQueue(poster);
  testHiddenWhileHeld(poster);
  testInsideASeeThroughHost(poster);

  // ── A click on the button ────────────────────────────────────────────────
  Time when = 10000;
  postButton(poster, wid, ButtonPress, Button1, 150, 34, 0, when);
  postButton(poster, wid, ButtonRelease, Button1, 150, 34, Button1Mask, when + 20);
  flushAndPump();
  std::snprintf(msg, sizeof(msg), "a press/release pair over the button clicked it (%d)", clicks);
  check(clicks == 1, msg);
  check(button.isToggled(), "and a toggling button is now on");

  // ── A drag on the knob, ending OUTSIDE the window ────────────────────────
  //
  // X gives the pressed window an implicit passive grab until the button is
  // released, so motion past the edge still arrives. That is what SetCapture
  // buys on Windows, and the reason neither peer needs an explicit grab.
  knob.setValue(0.5f, false);
  gestures = 0;
  when += 1000;
  postButton(poster, wid, ButtonPress, Button1, 60, 60, 0, when);
  for (int i = 1; i <= 10; ++i)
    postMotion(poster, wid, 60, 60 - i * 12, Button1Mask, when + (Time) i);
  postButton(poster, wid, ButtonRelease, Button1, 60, -60, Button1Mask, when + 40);
  flushAndPump();
  std::snprintf(msg, sizeof(msg), "dragging up from 0.50 to %.2f, ending outside the window",
                knob.value());
  check(knob.value() > 0.9f, msg);
  check(gestures == 1, "as exactly one gesture");

  // ── Double click ─────────────────────────────────────────────────────────
  //
  // X has no such thing: the server reports two presses and every toolkit
  // decides for itself. A knob that would not return to its default on a
  // double click is a control users quietly stop trusting.
  knob.setDefaultValue(0.25f);
  knob.setValue(0.9f, false);
  when += 1000;
  postButton(poster, wid, ButtonPress, Button1, 60, 60, 0, when);
  postButton(poster, wid, ButtonRelease, Button1, 60, 60, Button1Mask, when + 5);
  postButton(poster, wid, ButtonPress, Button1, 60, 60, 0, when + 60);
  postButton(poster, wid, ButtonRelease, Button1, 60, 60, Button1Mask, when + 65);
  flushAndPump();
  std::snprintf(msg, sizeof(msg), "two presses 60 ms apart return the knob to its default (%.2f)",
                knob.value());
  check(std::fabs(knob.value() - 0.25f) < 1e-3f, msg);

  // And two presses far apart are NOT a double click, which is the half that
  // a fixed window gets wrong in the other direction.
  knob.setValue(0.9f, false);
  when += 5000;
  postButton(poster, wid, ButtonPress, Button1, 60, 60, 0, when);
  postButton(poster, wid, ButtonRelease, Button1, 60, 60, Button1Mask, when + 5);
  postButton(poster, wid, ButtonPress, Button1, 60, 60, 0, when + 900);
  postButton(poster, wid, ButtonRelease, Button1, 60, 60, Button1Mask, when + 905);
  flushAndPump();
  std::snprintf(msg, sizeof(msg), "and 900 ms apart is two clicks, not one double (%.2f)",
                knob.value());
  check(std::fabs(knob.value() - 0.25f) > 1e-3f, msg);
  (void) doubles;

  // ── The wheel, which X delivers as buttons 4 and 5 ───────────────────────
  knob.setValue(0.5f, false);
  const float beforeWheel = knob.value();
  when += 1000;
  postButton(poster, wid, ButtonPress, Button4, 60, 60, 0, when);
  flushAndPump();
  std::snprintf(msg, sizeof(msg), "a Button4 press over the knob moves it from %.2f to %.2f",
                beforeWheel, knob.value());
  check(knob.value() > beforeWheel, msg);

  const float beforeDown = knob.value();
  when += 100;
  postButton(poster, wid, ButtonPress, Button5, 60, 60, 0, when);
  flushAndPump();
  check(knob.value() < beforeDown, "and Button5 moves it back down");

  // ── Resizing ─────────────────────────────────────────────────────────────
  window.setSize(320, 200);
  flushAndPump();
  std::snprintf(msg, sizeof(msg), "resizing gives a %dx%d buffer", window.bitmap().width(),
                window.bitmap().height());
  check(window.bitmap().width() == 320 && window.bitmap().height() == 200, msg);
  check(page.bounds().w == 320.0f, "and the content is resized with it");

  // ── HiDPI ────────────────────────────────────────────────────────────────
  //
  // Forced rather than waited for. This server reports 96 DPI and no Xft.dpi,
  // so nothing here would take the scaled path on its own -- and a HiDPI bug
  // that only appears on somebody else's laptop is the kind this test exists to
  // stop. setScale is the same call the LV2 UI extension's ui:scaleFactor makes.
  window.setScale(2.0f);
  window.setLogicalSize(320.0f, 200.0f);
  flushAndPump();
  std::snprintf(msg, sizeof(msg), "at 200%% a 320x200 editor asks the server for a %dx%d buffer",
                window.bitmap().width(), window.bitmap().height());
  check(window.bitmap().width() == 640 && window.bitmap().height() == 400, msg);
  std::snprintf(msg, sizeof(msg), "and the component tree is still laid out at %gx%g",
                page.bounds().w, page.bounds().h);
  check(page.bounds().w == 320.0f && page.bounds().h == 200.0f, msg);

  // The bounding box of everything drawn, at each scale. Geometry rather than a
  // count of lit pixels: a one-unit stroke is one device pixel at 100% and two
  // at 200%, and antialiased edges cross any brightness threshold differently
  // at the two resolutions.
  {
    auto drawnExtent = [&](int* w, int* h) {
      int minx = 1 << 30, miny = 1 << 30, maxx = -1, maxy = -1;
      const Bitmap& bm = window.bitmap();
      const PremulColour ground = bm.pixelAt(1, 1);
      for (int y = 0; y < bm.height(); ++y)
        for (int x = 0; x < bm.width(); ++x) {
          const PremulColour px = bm.pixelAt(x, y);
          if (px.r == ground.r && px.g == ground.g && px.b == ground.b) continue;
          if (x < minx) minx = x;
          if (y < miny) miny = y;
          if (x > maxx) maxx = x;
          if (y > maxy) maxy = y;
        }
      *w = maxx - minx + 1;
      *h = maxy - miny + 1;
    };
    int wTwo = 0, hTwo = 0, wOne = 0, hOne = 0;
    drawnExtent(&wTwo, &hTwo);
    window.setScale(1.0f);
    window.setLogicalSize(320.0f, 200.0f);
    flushAndPump();
    drawnExtent(&wOne, &hOne);
    std::snprintf(msg, sizeof(msg), "everything drawn spans %dx%d device pixels at 100%% and "
                  "%dx%d at 200%%", wOne, hOne, wTwo, hTwo);
    // Within 3%: the two images are rasterised INDEPENDENTLY at different
    // resolutions, so the outermost antialiased column lands differently.
    const bool wOk = wOne > 0 && std::fabs((double) wTwo / (wOne * 2.0) - 1.0) < 0.03;
    const bool hOk = hOne > 0 && std::fabs((double) hTwo / (hOne * 2.0) - 1.0) < 0.03;
    check(wOk && hOk, msg);
  }

  // And the pointer still lands on the control. X reports DEVICE pixels, so at
  // 200% an unconverted position is twice the coordinate the knob was drawn at.
  {
    window.setScale(2.0f);
    window.setLogicalSize(320.0f, 200.0f);
    flushAndPump();
    const float was = knob.value();
    const Point centre{knob.bounds().x + knob.bounds().w * 0.5f,
                       knob.bounds().y + knob.bounds().h * 0.5f};
    const int dx = (int) (centre.x * 2.0f), dy = (int) (centre.y * 2.0f);
    when += 1000;
    postButton(poster, wid, ButtonPress, Button1, dx, dy, 0, when);
    for (int i = 1; i <= 8; ++i)
      postMotion(poster, wid, dx, dy - i * 10, Button1Mask, when + (Time) i);
    postButton(poster, wid, ButtonRelease, Button1, dx, dy - 80, Button1Mask, when + 40);
    flushAndPump();
    std::snprintf(msg, sizeof(msg), "a drag at device (%d,%d) reaches the knob at logical "
                  "(%.0f,%.0f) and moved it from %.2f to %.2f", dx, dy, centre.x,
                  centre.y, was, knob.value());
    check(knob.value() != was, msg);
    window.setScale(1.0f);
    window.setLogicalSize(320.0f, 200.0f);
    flushAndPump();
  }

  // ── The whole editor, as a format wrapper opens it ───────────────────────
  {
    static const char* kShapes[] = {"Sine", "Saw", "Square"};
    static const sonore::ParamInfo kParams[3] = {
        {"gain", "Gain", "dB", -60.0f, 6.0f, 0.0f, 0},
        {"freq", "Freq", "Hz", 20.0f, 20000.0f, 440.0f, 0},
        {"shape", "Shape", "", 0.0f, 2.0f, 0.0f, 3, nullptr, kShapes, 3},
    };
    float values[3] = {0.0f, 440.0f, 0.0f};
    int sets = 0, begins = 0, ends = 0;

    EditorHost host;
    host.getParameter = [&](int i) { return values[i]; };
    host.setParameter = [&](int i, float v) { values[i] = v; ++sets; };
    host.beginGesture = [&](int) { ++begins; };
    host.endGesture = [&](int) { ++ends; };

    NativeEditor editor;
    check(NativeEditor::isAvailable(), "the native editor reports itself available on X11");
    check(editor.open(nullptr, kParams, 3, host, 380, 160), "and opens");

    if (editor.isOpen()) {
      std::printf("  ---- text is %s ----\n",
                  editor.hasText() ? "being drawn" : "ABSENT: no system typeface found");
      const Window ewid = (Window) (uintptr_t) editor.handle();

      // Coordinates from the same constants GenericEditor::resized() uses.
      const int rowY = (int) (GenericEditor::kPadding + GenericEditor::kRowHeight * 0.5f);
      const float trackX = GenericEditor::kPadding + GenericEditor::kLabelWidth + 8.0f;
      // From the EDITOR's width, not the window's. They stopped being the same
      // when the editor moved inside a Viewport, which takes a scroll bar's
      // width off it -- and this went on saying 380 and clicking past the end
      // of the track. It still passed, because the check only asks whether the
      // value went up, which is the kind of pass that hides a stale coordinate.
      const float editorW = editor.content() ? editor.content()->bounds().w : 380.0f;
      const float trackW =
          editorW - trackX - GenericEditor::kValueWidth - GenericEditor::kPadding * 2.0f;

      auto pumpEditor = [&]() {
        XFlush(poster);
        for (int i = 0; i < 40; ++i) {
          editor.pumpEvents();
          usleep(2000);
        }
      };

      when += 1000;
      postButton(poster, ewid, ButtonPress, Button1, (int) (trackX + trackW * 0.1f), rowY, 0, when);
      // 0.75, not 0.95: the track is inset by half a knob at each end, so 0.95
      // of the BOUNDS pins the value at its maximum -- and a value stuck at the
      // clamp would read the same whether the drag worked or not.
      postMotion(poster, ewid, (int) (trackX + trackW * 0.75f), rowY, Button1Mask, when + 10);
      postButton(poster, ewid, ButtonRelease, Button1, (int) (trackX + trackW * 0.75f), rowY,
                 Button1Mask, when + 20);
      pumpEditor();
      // Checked against the value the track position IMPLIES, not against a
      // direction. "It went up" was the old assertion, and it only held because
      // of where the track happened to be; the geometry moved twice under it and
      // it kept passing anyway. This verifies the whole chain -- event, router,
      // widget, attachment, host -- lands on the number the pixel says.
      //
      // Slider insets the track by half a knob (7px) at each end, so a click x
      // maps to (x - 7) / (w - 14).
      const float clickAt = trackW * 0.75f;
      const float expectedNorm = (clickAt - 7.0f) / (trackW - 14.0f);
      const float expectedDb = -60.0f + expectedNorm * 66.0f;
      std::snprintf(msg, sizeof(msg),
                    "a drag to 75%% of the track gave %.1f dB against the %.1f the geometry "
                    "implies, as %d begin/%d end", values[0], expectedDb, begins, ends);
      check(std::fabs(values[0] - expectedDb) < 0.5f && begins == 1 && ends == 1, msg);
      check(values[1] == 440.0f, "and left every other parameter where it was");

      // The clock. On X11 it rides on processEvents rather than on a WM_TIMER,
      // and it has the same job: bring the host's value back into the widget
      // when nothing has touched the window.
      values[0] = -48.0f;
      const int setsBefore = sets;
      pumpEditor();
      const float shown = editor.content() ? editor.content()->parameterValueShown(0) : 0.0f;
      std::snprintf(msg, sizeof(msg), "the clock pulled -48 dB back into the control (showing %.1f)",
                    shown);
      check(std::fabs(shown - (-48.0f)) < 0.01f, msg);
      check(sets == setsBefore, "and syncing set NOTHING back -- the feedback loop stays open");
    }

    editor.close();
    check(!editor.isOpen(), "the native editor closes");
    editor.close();
    check(!editor.isOpen(), "and closing twice is harmless");
  }

  // ── Closing ──────────────────────────────────────────────────────────────
  window.close();
  check(!window.isOpen(), "closing releases the window");
  check(window.connectionFd() < 0, "and the connection is gone with it");

  // -- A real popup menu -----------------------------------------------------
  //
  // The X half of what native_window_test checks on Windows. Two things here
  // are X-specific and both are the difference between a menu and a rectangle:
  // override_redirect, which tells the window manager to keep its hands off, and
  // an active pointer grab, which is what makes a press outside the menu arrive
  // at the menu at all.
  std::printf("\n-- popup window --\n");
  {
    auto face = systemTypeface();
    // QUALIFIED. Xlib typedefs a global `Font` (an XID for a server-side font
    // from before client-side rendering existed), so under
    // `using namespace sonore::gfx` the bare name is ambiguous. Nothing can be
    // undefined here -- it is a typedef, not a macro -- so any file that uses
    // both spells ours out. See the note at the top of window_x11.h.
    sonore::gfx::Font popupFont = face ? sonore::gfx::Font(face, 13.0f) : sonore::gfx::Font();

    PopupMenu menu;
    menu.addItem(1, "Sine", true, true);
    menu.addItem(2, "Saw");
    menu.addItem(3, "Square");

    int chosen = -999, calls = 0;
    PopupWindow popup;
    check(popup.show(menu, popupFont, 200.0f, 200.0f, 24.0f, 1920.0f, 1080.0f,
                     [&](int id) {
                       chosen = id;
                       ++calls;
                     }),
          "a popup menu opens as a real X window");

    if (popup.isOpen()) {
      const Window pwid = (Window) (uintptr_t) popup.handle();
      check(pwid != 0, "with a window of its own");

      // override_redirect is what every menu on every X desktop sets. Without
      // it a tiling window manager puts the plugin's menu in its own tile.
      XWindowAttributes attrs{};
      XGetWindowAttributes(poster, pwid, &attrs);
      check(attrs.override_redirect != 0,
            "override-redirect, so no window manager reframes or retiles it");

      auto pumpPopup = [&]() {
        XFlush(poster);
        for (int i = 0; i < 40 && popup.isOpen(); ++i) {
          popup.tick();
          usleep(2000);
        }
      };

      Time t = 90000;
      const int itemY = (int) (PopupMenu::kPaddingY + PopupMenu::kItemHeight * 1.5f);
      postButton(poster, pwid, ButtonPress, Button1, 30, itemY, 0, t);
      pumpPopup();
      std::snprintf(msg, sizeof(msg), "pressing the second item returns id %d, once (%d)", chosen,
                    calls);
      check(chosen == 2 && calls == 1, msg);
      check(!popup.isOpen(), "and the tick that followed closed the window");
    }

    // -- Dismissed from outside --
    //
    // Negative coordinates are exactly what a press outside looks like to a
    // window holding an owner_events-false grab.
    chosen = -999;
    calls = 0;
    check(popup.show(menu, popupFont, 200.0f, 200.0f, 24.0f, 1920.0f, 1080.0f,
                     [&](int id) {
                       chosen = id;
                       ++calls;
                     }),
          "a second menu opens");
    if (popup.isOpen()) {
      const Window pwid = (Window) (uintptr_t) popup.handle();
      Time t = 95000;
      postButton(poster, pwid, ButtonPress, Button1, -50, -50, 0, t);
      XFlush(poster);
      for (int i = 0; i < 40 && popup.isOpen(); ++i) {
        popup.tick();
        usleep(2000);
      }
      std::snprintf(msg, sizeof(msg), "a press outside dismisses with %d, not a choice", chosen);
      check(chosen == 0 && calls == 1, msg);
      check(!popup.isOpen(), "and it closes");
    }

    popup.close();
    check(!popup.isOpen(), "closing an already-closed popup is harmless");

    // The grab really is gone. A grab that outlived its window would leave the
    // whole desktop unable to click on anything until this process exits, which
    // is the single worst thing a plugin can do to somebody's session -- and it
    // would not show up as a failure anywhere else.
    Window probeWin = XCreateSimpleWindow(poster, DefaultRootWindow(poster), 0, 0, 10, 10, 0, 0, 0);
    // MAPPED, and waited for. XGrabPointer refuses a window that is not
    // viewable and answers GrabNotViewable, which is not the answer this is
    // asking about -- the first version of this check read that 3 as a failure
    // and blamed correct code.
    XMapWindow(poster, probeWin);
    XSync(poster, 0);
    int grabResult = XGrabPointer(poster, probeWin, 0, ButtonPressMask, GrabModeAsync,
                                  GrabModeAsync, 0, 0, CurrentTime);
    for (int i = 0; i < 20 && grabResult == GrabNotViewable; ++i) {
      usleep(5000);
      XSync(poster, 0);
      grabResult = XGrabPointer(poster, probeWin, 0, ButtonPressMask, GrabModeAsync, GrabModeAsync,
                                0, 0, CurrentTime);
    }
    // AlreadyGrabbed is the one answer that would mean the popup's grab
    // outlived it. Anything else -- success, or a server that will not grab for
    // an unrelated reason -- means the pointer is not ours any more.
    std::snprintf(msg, sizeof(msg), "the pointer grab was released (XGrabPointer returns %d)",
                  grabResult);
    check(grabResult != AlreadyGrabbed, msg);
    XUngrabPointer(poster, CurrentTime);
    XDestroyWindow(poster, probeWin);
    XFlush(poster);

    PopupMenu nothing;
    check(!popup.show(nothing, popupFont, 0.0f, 0.0f, 0.0f, 1920.0f, 1080.0f, [](int) {}),
          "an empty menu refuses to open rather than showing an empty box");
  }

  testClipboardWindows(poster);
  testPopupTakesTheMouse(poster);
  testTextDrop(poster);
  testDragOut(poster);

  // -- Keys, through a real server -------------------------------------------
  //
  // Synthesised from a KEYSYM rather than a hard-coded keycode: a keycode is
  // whatever the running server assigned to a physical key and differs between
  // machines, so XKeysymToKeycode is the only way to post "the R key" and mean
  // it. The peer then runs XLookupString on the result exactly as it would for
  // a real press, which is the point -- what is being checked is the SDK's
  // translation, and it only translates what the layout hands it.
  std::printf("\n-- keyboard --\n");
  {
    auto face = systemTypeface();
    sonore::gfx::Font keyFont = face ? sonore::gfx::Font(face, 13.0f) : sonore::gfx::Font();

    Component page2;
    page2.setBounds({0.0f, 0.0f, 260.0f, 60.0f});
    TextEditor field;
    field.setFont(keyFont);
    field.setBounds({10.0f, 10.0f, 240.0f, 26.0f});
    page2.addChild(&field);

    NativeWindowX11 keyWindow;
    check(keyWindow.open(nullptr, page2, 260, 60), "a window with a text field opens");
    if (keyWindow.isOpen()) {
      const Window kwid = (Window) (uintptr_t) keyWindow.handle();
      keyWindow.router()->setFocus(&field);
      check(field.hasKeyboardFocus(), "and the field has focus");

      Time kt = 200000;
      auto postKey = [&](KeySym sym, unsigned state) {
        XEvent e{};
        e.type = x11::kKeyPressEvent;
        e.xkey.display = poster;
        e.xkey.window = kwid;
        e.xkey.root = DefaultRootWindow(poster);
        e.xkey.subwindow = 0;
        e.xkey.time = (kt += 10);
        e.xkey.x = 20;
        e.xkey.y = 20;
        e.xkey.x_root = 20;
        e.xkey.y_root = 20;
        e.xkey.state = state;
        e.xkey.keycode = XKeysymToKeycode(poster, sym);
        e.xkey.same_screen = 1;
        e.xkey.send_event = 1;
        XSendEvent(poster, kwid, 0, KeyPressMask, &e);
      };
      auto pumpKeys = [&]() {
        XFlush(poster);
        for (int i = 0; i < 40; ++i) {
          keyWindow.processEvents();
          usleep(2000);
        }
      };

      postKey(0x048, ShiftMask); // XK_H
      postKey(0x069, 0);         // XK_i
      pumpKeys();
      std::snprintf(msg, sizeof(msg), "two key events typed \"%s\"", field.getText().c_str());
      check(field.getText() == "Hi", msg);

      postKey(0xff08, 0); // XK_BackSpace
      pumpKeys();
      check(field.getText() == "H", "XK_BackSpace deletes one");

      postKey(0xff50, 0); // XK_Home
      postKey(0x04f, ShiftMask);
      pumpKeys();
      std::snprintf(msg, sizeof(msg), "XK_Home then O gives \"%s\"", field.getText().c_str());
      check(field.getText() == "OH", msg);

      // Return produces "\r" from XLookupString as well as a keysym. Letting
      // that through as a CHARACTER would type a carriage return into the
      // field on top of handling the key -- which is why the peer only reads
      // text when the key is not a named one.
      int returns = 0;
      field.onReturn = [&](const std::string&) { ++returns; };
      const std::string before = field.getText();
      postKey(0xff0d, 0); // XK_Return
      pumpKeys();
      std::snprintf(msg, sizeof(msg), "XK_Return fired %d return(s) and left the text as \"%s\"",
                    returns, field.getText().c_str());
      check(returns == 1 && field.getText() == before, msg);

      // ── Ctrl+A, which did nothing at all until this test existed ──
      //
      // XLookupString APPLIES Ctrl: Ctrl+A comes back as 0x01, not 'a'. So the
      // peer delivered a control code, TextEditor compared it against 'a' and
      // found no match, and select-all, copy, cut and paste by keyboard did
      // nothing in any plugin built with this SDK.
      //
      // Every unit test passed throughout, because they synthesise a KeyPress
      // with character 'a' and ctrlDown -- something the peer could not
      // produce. The bug lived in the gap between the two layers, which is the
      // only place this test can reach.
      field.setText("hello world");
      pumpKeys();
      postKey(0x061, ControlMask); // Ctrl+XK_a
      pumpKeys();
      std::snprintf(msg, sizeof(msg), "Ctrl+A selected %d of %d characters",
                    field.selectionEnd() - field.selectionStart(),
                    (int) field.getText().size());
      check(field.selectionEnd() - field.selectionStart() == 11, msg);

      // And an ordinary letter still types, which is the half a careless fix
      // breaks: taking the character from the keysym for EVERYTHING would give
      // an American keyboard to everybody with a layout.
      field.setText("");
      pumpKeys();
      postKey(0x07a, 0); // XK_z
      pumpKeys();
      std::snprintf(msg, sizeof(msg), "and an unmodified letter still types (\"%s\")",
                    field.getText().c_str());
      check(field.getText() == "z", msg);

      // The keypad's signs are keys of their own.
      KeyPress last;
      keyWindow.router()->onUnhandledKey = [&](const KeyPress& key) {
        last = key;
        return true;
      };
      // Shift+Tab is a keysym of its own on X, ISO_Left_Tab, and the keypad with
      // Num Lock off sends its arrows as another set: neither was a key at all.
      {
        // Asked before the tree is, which would take them.
        keyWindow.router()->onKeyFirst = [&](const KeyPress& key) {
          last = key;
          return true;
        };
        const auto keyFor = [&](KeySym sym, unsigned state) {
          last = KeyPress();
          postKey(sym, state);
          pumpKeys();
          return last.keyCode;
        };
        const int back = keyFor(0xff09, ShiftMask);
        std::snprintf(msg, sizeof(msg), "Shift+Tab arrives as Tab with Shift (key %d, shift %d)", back,
                      (int) last.shiftDown);
        check(back == KeyPress::Tab && last.shiftDown, msg);
        const struct { KeySym sym; int key; } pad[] = {
            {0xff95, KeyPress::Home}, {0xff96, KeyPress::Left},   {0xff97, KeyPress::Up},
            {0xff98, KeyPress::Right}, {0xff99, KeyPress::Down},  {0xff9a, KeyPress::PageUp},
            {0xff9b, KeyPress::PageDown}, {0xff9c, KeyPress::End}, {0xff9f, KeyPress::Delete}};
        int heard = 0;
        for (const auto& k : pad) heard += keyFor(k.sym, 0) == k.key;
        std::snprintf(msg, sizeof(msg), "the keypad without Num Lock is arrows and paging: %d of 9", heard);
        check(heard == 9, msg);
        keyWindow.router()->onKeyFirst = nullptr;
      }
      postKey(0xffab, ControlMask); // XK_KP_Add
      pumpKeys();
      check(last.character == '+' && last.ctrlDown, "and Ctrl with the keypad's + is Ctrl and +");
      keyWindow.router()->onUnhandledKey = nullptr;

      // ── And outside Latin-1 ──
      //
      // The peer asked XLookupString, which answers in Latin-1 whatever the
      // locale: a Polish, Greek or Russian keyboard typed nothing into a preset's
      // name. A key nobody uses is given the letters for a moment, because the
      // server this runs on has an American layout.
      int least = 0, most = 0, per = 0;
      XDisplayKeycodes(poster, &least, &most);
      int spare = 0;
      for (int code = most; code >= least && !spare; --code) {
        KeySym* has = XGetKeyboardMapping(poster, (KeyCode) code, 1, &per);
        bool empty = has != nullptr;
        for (int i = 0; has && i < per; ++i) empty = empty && has[i] == 0;
        if (has) XFree(has);
        if (empty) spare = code;
      }
      if (spare) {
        const auto typeAs = [&](KeySym sym) {
          KeySym to[1] = {sym};
          XChangeKeyboardMapping(poster, spare, 1, to, 1);
          XSync(poster, 0);
          pumpKeys(); // the news of it
          postKey(sym, 0);
          pumpKeys();
        };
        field.setText("");
        typeAs(0x1b3);  // XK_lstroke
        typeAs(0x6c4);  // XK_Cyrillic_de
        typeAs(0xfe51); // XK_dead_acute, which waits for its letter
        postKey(0x065, 0);
        pumpKeys();
        KeySym none[1] = {0};
        XChangeKeyboardMapping(poster, spare, 1, none, 1);
        XSync(poster, 0);
        std::snprintf(msg, sizeof(msg), "a Polish, a Russian and an accented letter type \"%s\"",
                      field.getText().c_str());
        check(field.getText() == "\xc5\x82\xd0\xb4\xc3\xa9", msg);

        // Ctrl+A with a Russian layout: one beside an American one, and one alone.
        const auto selectedBy = [&](int code, KeySym* to, int count) {
          XChangeKeyboardMapping(poster, code, count, to, 1);
          XSync(poster, 0);
          field.setText("hello");
          pumpKeys();
          postKey(0x6c6, ControlMask); // XK_Cyrillic_ef, where A is
          pumpKeys();
          return field.selectionEnd() - field.selectionStart();
        };
        KeySym both[4] = {0x6c6, 0x6e6, 0x061, 0x041};
        const int beside = selectedBy(spare, both, 4);
        XChangeKeyboardMapping(poster, spare, 1, none, 1);
        const int home = XKeysymToKeycode(poster, 0x061);
        KeySym* was = XGetKeyboardMapping(poster, (KeyCode) home, 1, &per);
        const int alone = selectedBy(home, both, 2);
        XChangeKeyboardMapping(poster, home, per, was, 1);
        XFree(was);
        XSync(poster, 0);
        pumpKeys();
        std::snprintf(msg, sizeof(msg), "Ctrl+A on a Russian layout selects %d and %d of 5 (key %d)",
                      beside, alone, home);
        check(beside == 5 && alone == 5, msg);
      } else {
        std::printf("  SKIPPED the other alphabets: this server has no key to spare\n");
      }
    }
    keyWindow.close();
    page2.removeChild(&field);
  }

  // -- Whose keyboard it is -------------------------------------------------
  std::printf("\n-- the keyboard, inside a host --\n");
  {
    XSetWindowAttributes plain{};
    plain.override_redirect = 1; // so no window manager has a say
    const Window hostWindow =
        XCreateWindow(poster, DefaultRootWindow(poster), 0, 0, 300, 120, 0, CopyFromParent,
                      InputOutput, CopyFromParent, CWOverrideRedirect, &plain);
    XMapWindow(poster, hostWindow);
    XSync(poster, 0);
    XSetInputFocus(poster, hostWindow, RevertToParent, CurrentTime);
    XSync(poster, 0);

    Component page;
    TextEditor field;
    field.setBounds({10.0f, 10.0f, 200.0f, 24.0f});
    Slider knob;
    knob.setBounds({10.0f, 60.0f, 200.0f, 20.0f});
    page.addChild(&field);
    page.addChild(&knob);
    NativeWindowX11 plugin;
    check(plugin.open((void*) (uintptr_t) hostWindow, page, 240, 100), "a plugin opens in a host");
    const Window pw = (Window) (uintptr_t) plugin.handle();
    Time t = 400000;
    const auto focusNow = [&] {
      XFlush(poster);
      for (int i = 0; i < 40; ++i) {
        plugin.processEvents();
        usleep(2000);
      }
      Window has = 0;
      int revert = 0;
      XGetInputFocus(poster, &has, &revert);
      return has;
    };
    const auto focusAfterClick = [&](int x, int y) {
      postButton(poster, pw, ButtonPress, Button1, x, y, 0, t += 1000);
      postButton(poster, pw, ButtonRelease, Button1, x, y, Button1Mask, t += 10);
      return focusNow();
    };
    if (focusAfterClick(-1000, -1000) == hostWindow) {
      check(focusAfterClick(60, 70) == hostWindow, "a click on a slider leaves it with the host");
      check(focusAfterClick(60, 20) == pw, "a click in a text field brings it here");
      check(focusAfterClick(60, 70) == hostWindow, "a click away gives it back");
      check(focusAfterClick(60, 20) == pw, "and brings it again");
      // The user plays from the host, the caret still in the field.
      XSetInputFocus(poster, hostWindow, RevertToParent, CurrentTime);
      check(focusNow() == hostWindow && plugin.router()->focused() == &field, "the host takes it, and keeps it");
      check(focusAfterClick(60, 20) == pw, "until the next click in that same field");
      check(focusAfterClick(60, 20) == pw, "or a second one");
      check(focusAfterClick(60, 70) == hostWindow, "and a click away still gives it back");
      check(focusAfterClick(60, 20) == pw, "and a field has it once more");
      plugin.close();
      Window has = 0;
      int revert = 0;
      XGetInputFocus(poster, &has, &revert);
      check(has == hostWindow, "closing in the middle of typing gives it back too");
    } else {
      std::printf("  SKIPPED: this desktop does not let a test have the keyboard\n");
    }
    plugin.close();
    page.removeChild(&field);
    page.removeChild(&knob);
    XDestroyWindow(poster, hostWindow);
    XFlush(poster);
  }

  // -- A window that goes in the middle of what it was told -----------------
  //
  // Under the address sanitizer this is the whole check: every one of these used
  // to go on through a router, a tree and a window that had been destroyed.
  std::printf("\n-- closed from inside --\n");
  {
    struct Editor {
      Component page;
      Button close;
      NativeWindowX11 window;
      Editor() {
        page.addChild(&close);
        close.setBounds({10.0f, 10.0f, 80.0f, 24.0f});
      }
      ~Editor() {
        window.close();
        page.removeChild(&close);
      }
    };
    auto editor = std::unique_ptr<Editor>(new Editor());
    check(editor->window.open(nullptr, editor->page, 200, 60), "a window with a Close button");
    editor->close.onClick = [&]() { editor.reset(); };
    const Window ew = (Window) (uintptr_t) editor->window.handle();
    postButton(poster, ew, ButtonPress, Button1, 30, 20, 0, 500000);
    postButton(poster, ew, ButtonRelease, Button1, 30, 20, Button1Mask, 500010);
    postMotion(poster, ew, 31, 21, 0, 500020); // and one more, for nobody
    XFlush(poster);
    for (int i = 0; i < 200 && editor; ++i) {
      editor->window.processEvents();
      usleep(2000);
    }
    check(editor == nullptr, "which destroys the whole of it");

    editor.reset(new Editor());
    editor->window.onTick = [&]() { editor.reset(); };
    editor->window.open(nullptr, editor->page, 200, 60);
    editor->window.processEvents();
    check(editor == nullptr, "and one that its own clock destroys");

    // A choice that opens the next menu, in the same object.
    auto face = systemTypeface();
    sonore::gfx::Font font = face ? sonore::gfx::Font(face, 13.0f) : sonore::gfx::Font();
    PopupMenu menu;
    menu.addItem(1, "More...");
    menu.addItem(2, "Less");
    auto popup = std::unique_ptr<PopupWindow>(new PopupWindow());
    std::vector<int> heard;
    popup->show(menu, font, 200.0f, 200.0f, 24.0f, 0.0f, 0.0f, [&](int id) {
      heard.push_back(id);
      popup->show(menu, font, 220.0f, 220.0f, 24.0f, 0.0f, 0.0f, [&](int next) {
        heard.push_back(next + 10);
        popup.reset();
      }, 2.0f);
    }, 1.0f);
    for (int round = 0; round < 2 && popup; ++round) {
      const size_t before = heard.size();
      postButton(poster, (Window) (uintptr_t) popup->handle(), ButtonPress, Button1, 20, 14, 0,
                 510000 + 1000 * round);
      XFlush(poster);
      for (int i = 0; i < 200 && popup && heard.size() == before; ++i) {
        popup->tick();
        usleep(2000);
      }
    }
    check(!popup && heard == (std::vector<int>{1, 11}),
          "a choice opens the next menu, and that one's destroys them");

    // A whole editor, whose menu has "Close" in it.
    struct Page : AudioProcessorEditor {
      ComboBox box;
      Page() {
        addChild(&box);
        box.setItems({"Stay", "Close"});
        box.setBounds({10.0f, 10.0f, 100.0f, 24.0f});
      }
      ~Page() override { removeChild(&box); }
    };
    for (const bool byKey : {false, true}) {
      std::unique_ptr<NativeEditor> whole(new NativeEditor());
      Page* page = nullptr;
      int clocks = 0;
      whole->setContentFactory([&](const EditorHost&) {
        std::unique_ptr<Page> made(new Page());
        page = made.get();
        made->box.onChange = [&](int) { whole.reset(); };
        return std::unique_ptr<AudioProcessorEditor>(std::move(made));
      });
      whole->onClock = [&] { ++clocks; };
      if (!whole->open(nullptr, nullptr, 0, EditorHost(), 200, 100)) {
        check(false, "an editor opens");
        continue;
      }
      whole->pumpEvents();
      page->openComboMenu(page->box);
      const bool menuUp = whole->popup().isOpen();
      const Window at = (Window) (uintptr_t) (byKey ? whole->handle() : whole->popup().handle());
      if (byKey) {
        for (const KeySym sym : {0xff54, 0xff0d}) { // down, and Return
          XEvent e{};
          e.xkey.type = x11::kKeyPressEvent;
          e.xkey.window = at;
          e.xkey.root = DefaultRootWindow(poster);
          e.xkey.keycode = XKeysymToKeycode(poster, sym);
          e.xkey.same_screen = 1;
          XSendEvent(poster, at, 0, KeyPressMask, &e);
        }
      } else {
        postButton(poster, at, ButtonPress, Button1, 20, 14 + (int) PopupMenu::kItemHeight, 0, 520000);
      }
      XFlush(poster);
      for (int i = 0; i < 200 && whole; ++i) {
        whole->pumpEvents();
        usleep(2000);
      }
      check(menuUp && !whole && clocks > 0,
            byKey ? "and with the keyboard" : "a choice in an editor's menu may destroy the editor");
    }
  }

  // A drop-down filled again while its menu is up: a list of devices when one
  // is unplugged. What the row said is what is chosen, not the row's number.
  {
    struct Page : AudioProcessorEditor {
      ComboBox box;
      Page() {
        addChild(&box);
        box.setBounds({10.0f, 10.0f, 100.0f, 24.0f});
      }
      ~Page() override { removeChild(&box); }
    };
    using Items = std::vector<std::string>;
    const Items was = {"None", "Webcam", "Keys", "Keys", "Vocoder"};
    const struct {
      Items now;
      int click, chosen;
      const char* what;
    } cases[] = {
        {was, 3, 3, "a drop-down's menu chooses the row that was clicked"},
        {{"None", "Keys", "Keys", "Vocoder", "Zither"}, 4, 3, "and what it said, when the box has been filled again"},
        {{"None", "Keys", "Keys", "Vocoder"}, 3, 2, "the second of two that say the same"},
        {{"None", "Webcam", "Keys", "Vocoder"}, 3, 0, "or nothing, when that one has gone"},
        {{"Webcam", "Keys", "Keys", "Vocoder"}, 1, 0, "and it calls nobody for the one already chosen"},
        {{}, 2, -1, "nor for a box that has been emptied"},
    };
    for (const auto& c : cases) {
      NativeEditor whole;
      Page* page = nullptr;
      whole.setContentFactory([&](const EditorHost&) {
        std::unique_ptr<Page> made(new Page());
        page = made.get();
        return std::unique_ptr<AudioProcessorEditor>(std::move(made));
      });
      if (!whole.open(nullptr, nullptr, 0, EditorHost(), 200, 100)) {
        check(false, "an editor opens");
        continue;
      }
      page->box.setItems(was);
      int told = 0;
      page->box.onChange = [&](int) { ++told; };
      page->openComboMenu(page->box);
      const bool up = whole.popup().isOpen() && whole.popup().content();
      page->box.setItems(c.now);
      if (up) whole.popup().content()->dismissWith(c.click + 1);
      whole.popup().tick();
      check(up && page->box.selectedIndex() == c.chosen && told == (c.chosen > 0 ? 1 : 0), c.what);
    }
  }

  // -- text/uri-list, the format XDND actually delivers --------------------
  //
  // This is where a file drop breaks silently. Every desktop sends percent-
  // encoded file:// URIs, so a folder called "My Samples" arrives as
  // My%20Samples -- and a peer that did not decode it would hand the plugin a
  // path that does not exist, on the machines of exactly the users who name
  // folders with spaces in them.
  //
  // Reached through a friend so the parser can stay private: it is an
  // implementation detail of the protocol, not part of the peer's interface.
  std::printf("\n-- uri list --\n");
  {
    auto parse = [](const char* text) {
      return NativeWindowX11::parseUriListForTest(text, std::strlen(text));
    };

    {
      auto files = parse("file:///home/user/kick.wav\r\n");
      std::snprintf(msg, sizeof(msg), "one uri gives %d path(s): \"%s\"", (int) files.size(),
                    files.empty() ? "" : files[0].c_str());
      check(files.size() == 1 && files[0] == "/home/user/kick.wav", msg);
    }

    {
      auto files = parse("file:///home/user/My%20Samples/snare%20hit.wav\r\n");
      std::snprintf(msg, sizeof(msg), "percent-encoding is decoded: \"%s\"",
                    files.empty() ? "" : files[0].c_str());
      check(files.size() == 1 && files[0] == "/home/user/My Samples/snare hit.wav", msg);
    }

    {
      auto files = parse("file:///a.wav\r\nfile:///b.wav\r\nfile:///c.wav\r\n");
      std::snprintf(msg, sizeof(msg), "three uris give %d paths", (int) files.size());
      check(files.size() == 3 && files[2] == "/c.wav", msg);
    }

    {
      // RFC 2483 says lines starting with # are comments, and some sources
      // really do send one.
      auto files = parse("# comment\r\nfile:///a.wav\r\n");
      check(files.size() == 1 && files[0] == "/a.wav", "a comment line is skipped");
    }

    {
      // file://localhost/... is one path, not a host and a path. Some sources
      // send it and a peer that kept the hostname produces "localhost/home/..."
      auto files = parse("file://localhost/home/user/a.wav\r\n");
      std::snprintf(msg, sizeof(msg), "a localhost uri gives \"%s\"",
                    files.empty() ? "" : files[0].c_str());
      check(files.size() == 1 && files[0] == "/home/user/a.wav", msg);
    }

    {
      // Bare LF rather than CRLF: not what the RFC says, and what several
      // desktops send anyway.
      auto files = parse("file:///a.wav\nfile:///b.wav\n");
      check(files.size() == 2, "bare LF separators are accepted, because desktops send them");
    }

    {
      auto files = parse("");
      check(files.empty(), "an empty list gives no paths rather than one empty one");
      auto blank = parse("\r\n\r\n");
      check(blank.empty(), "and neither do blank lines");
    }

    {
      // A truncated escape at the very end must not read past the buffer.
      auto files = parse("file:///a%2");
      std::snprintf(msg, sizeof(msg), "a truncated escape is left alone: \"%s\"",
                    files.empty() ? "" : files[0].c_str());
      check(files.size() == 1 && files[0] == "/a%2", msg);
      auto bad = parse("file:///a%zz.wav");
      check(bad.size() == 1 && bad[0] == "/a%zz.wav", "and a non-hex escape is left alone too");
    }
  }

  // ── The clipboard, across a tooltip and a second editor ──────────────────
  //
  // A popup installed itself as the clipboard's window like any other, and its
  // close() uninstalled the clipboard outright: after the first tooltip, copy
  // and paste in the editor beneath it reached nothing outside the process.
  // And closing one of two editors left the other with no clipboard either,
  // the text just copied from the closed one gone with its window.
  std::printf("\n-- clipboard ownership --\n");
  {
    Component pageA, pageB, tip;
    pageA.setBounds({0.0f, 0.0f, 120.0f, 60.0f});
    pageB.setBounds({0.0f, 0.0f, 120.0f, 60.0f});
    tip.setBounds({0.0f, 0.0f, 80.0f, 20.0f});
    const Atom clipboardAtom = XInternAtom(poster, "CLIPBOARD", False);

    NativeWindowX11 editorA, editorB, tooltip;
    check(editorA.open(nullptr, pageA, 120, 60), "an editor window opens");
    check(tooltip.openPopup(tip, 300, 300, 80, 20, false), "and a tooltip over it");
    tooltip.close();
    check(*Clipboard::setter() != nullptr && *Clipboard::getter() != nullptr,
          "closing the tooltip leaves the editor serving the clipboard");
    Clipboard::setText("from A");
    check(XGetSelectionOwner(poster, clipboardAtom) == (Window) (uintptr_t) editorA.handle(),
          "and a copy in the editor still takes the X selection");

    check(editorB.open(nullptr, pageB, 120, 60), "a second editor opens");
    Clipboard::setText("from B");
    check(XGetSelectionOwner(poster, clipboardAtom) == (Window) (uintptr_t) editorB.handle(),
          "a copy there takes the selection for that window");
    editorB.close();
    check(XGetSelectionOwner(poster, clipboardAtom) == (Window) (uintptr_t) editorA.handle(),
          "closing it hands the selection to the editor still open");
    std::string pasted;
    check(Clipboard::getText(&pasted) && pasted == "from B",
          "with the text that was copied, still there to paste");
    editorA.close();
    check(*Clipboard::setter() == nullptr && *Clipboard::getter() == nullptr,
          "and with no editor open, nothing claims to serve");
  }

  // -- A whole drag, from another program ----------------------------------
  //
  // Everything above this drove the parts. The parts were right and no plugin
  // that checked a file's extension could be dropped on, because the window
  // asked it before it had asked the file manager for the names.
  std::printf("\n-- dragging files --\n");
  {
    Component page3;
    WavTarget wavs;
    wavs.setBounds({0.0f, 0.0f, 100.0f, 100.0f});
    page3.addChild(&wavs);
    NativeWindowX11 dropWindow;
    check(dropWindow.open(nullptr, page3, 200, 100), "a window with a target in its left half");
    const Window dropId = (Window) (uintptr_t) dropWindow.handle();
    const auto settle = [&](FileManager& from) {
      XSync(poster, 0);
      for (int i = 0; i < 30; ++i) {
        dropWindow.processEvents();
        usleep(1000);
        from.answer();
      }
    };

    // A desktop's window manager puts a new window where IT likes, a moment
    // after it opens. The drag says where it is on the DESKTOP, so one sent
    // just before that lands somewhere else, and the target rightly says no.
    for (int still = 0, tries = 0, wasX = 0, wasY = 0; still < 20 && tries < 300; ++tries) {
      int x = 0, y = 0;
      Window child = 0;
      dropWindow.processEvents();
      XTranslateCoordinates(poster, dropId, DefaultRootWindow(poster), 0, 0, &x, &y, &child);
      still = (x == wasX && y == wasY) ? still + 1 : 0;
      wasX = x;
      wasY = y;
      usleep(10000);
    }

    {
      FileManager from(poster, dropId, "file:///home/u/My%20Samples/kick.wav\r\n");
      from.enter();
      from.moveTo(50, 50);
      settle(from);
      check(from.statuses == 1, "hovering is answered, once");
      check(from.willTake, "a target that looks for .wav takes a .wav while it is still in the air");
      check(wavs.askedBlind == 0, "and was never asked about files it was not told the names of");
      check(wavs.enters == 1 && wavs.exits == 0, "it is lit");
      from.moveTo(150, 50);
      settle(from);
      check(from.statuses == 2 && !from.willTake, "over the other half there is nothing to take it");
      check(wavs.exits == 1, "and the target is no longer lit");
      from.moveTo(50, 50);
      settle(from);
      check(from.willTake && from.served == 1, "back again, and the list was only fetched once");
      from.drop();
      settle(from);
      check(wavs.drops == 1 && wavs.got.size() == 1 && wavs.got[0] == "/home/u/My Samples/kick.wav",
            "letting go delivers the path");
      check(from.finishes == 1 && from.took, "and tells the file manager it was taken");
      check(wavs.enters == wavs.exits, "with nothing left lit");
      XDestroyWindow(poster, from.window);
    }
    {
      wavs.forget();
      FileManager from(poster, dropId, "file:///home/u/notes.txt\r\n");
      from.enter();
      from.moveTo(50, 50);
      settle(from);
      check(from.statuses == 1 && !from.willTake, "a text file is refused before it is let go");
      from.leave();
      settle(from);
      check(wavs.enters == 0 && wavs.drops == 0, "and leaves no trace");
      XDestroyWindow(poster, from.window);
    }
    {
      // Hover, and every message of the drag, before the window reads one.
      wavs.forget();
      FileManager from(poster, dropId, "file:///a.wav\r\n");
      from.enter();
      from.moveTo(50, 50);
      from.drop();
      settle(from);
      check(wavs.drops == 1 && from.finishes == 1 && from.took,
            "a drop that overtakes the file list waits for it");
      XDestroyWindow(poster, from.window);
    }
    {
      // A program that offers a list and then has none to give.
      wavs.forget();
      FileManager from(poster, dropId, "");
      from.enter();
      from.moveTo(50, 50);
      settle(from);
      check(from.statuses == 1 && !from.willTake, "a list that never comes is a refusal, not a hang");
      XDestroyWindow(poster, from.window);
    }

    // The file manager crashes while its drag is over the window. Writing to
    // a window that is gone is an X error, and what Xlib does with an X error
    // nobody handles is exit() -- in a plugin, taking the host and the
    // session with it. Reaching the next line is the check.
    std::fflush(stdout);
    {
      wavs.forget();
      FileManager from(poster, dropId, "file:///a.wav\r\n");
      from.enter();
      from.moveTo(50, 50);
      settle(from);
      from.moveTo(150, 50);
      XDestroyWindow(poster, from.window);
      settle(from);
      check(dropWindow.isOpen(), "the file manager dies mid-drag and the host does not");
    }
    {
      wavs.forget();
      FileManager from(poster, dropId, "file:///a.wav\r\n");
      from.enter();
      from.moveTo(50, 50);
      settle(from);
      const bool lit = wavs.enters == 1 && wavs.exits == 0;
      XDestroyWindow(poster, from.window);
      settle(from);
      check(lit && wavs.exits == 1, "and a target it was hovering over goes dark");
    }
    {
      // The same for the clipboard: whoever pasted may be gone before the
      // answer is.
      dropWindow.setClipboardText("copied");
      const Window asker = XCreateSimpleWindow(poster, DefaultRootWindow(poster), 0, 0, 8, 8, 0, 0, 0);
      const Atom utf8 = XInternAtom(poster, "UTF8_STRING", 0);
      XConvertSelection(poster, XInternAtom(poster, "CLIPBOARD", 0), utf8, utf8, asker, CurrentTime);
      XDestroyWindow(poster, asker);
      XSync(poster, 0);
      for (int i = 0; i < 20; ++i) {
        dropWindow.processEvents();
        usleep(1000);
      }
      check(dropWindow.isOpen(), "a program that pastes and quits does not take the host along");
    }
    dropWindow.close();
    page3.removeChild(&wavs);
  }

  // -- The host's window goes first ------------------------------------------
  //
  // It takes ours with it, and nothing tells us but an event that may not have
  // been read yet. Each of these ended the process before it was looked at,
  // the first of them on the way out of an ordinary close.
  std::printf("\n-- the host's window goes first --\n");
  std::fflush(stdout);
  {
    Component page4;
    Slider dial(Slider::Style::Rotary);
    dial.setBounds({10.0f, 10.0f, 80.0f, 80.0f});
    page4.addChild(&dial);
    NativeWindowX11 child;
    const auto hostWindow = [&] {
      const Window w = XCreateSimpleWindow(poster, DefaultRootWindow(poster), 0, 0, 300, 200, 0, 0, 0);
      XMapWindow(poster, w);
      XSync(poster, 0);
      return w;
    };
    const auto openIn = [&](Window w) {
      const bool ok = child.open((void*) (uintptr_t) w, page4, 200, 100);
      child.processEvents();
      return ok;
    };
    const auto destroy = [&](Window w) {
      XDestroyWindow(poster, w);
      XSync(poster, 0);
    };

    Window host = hostWindow();
    check(openIn(host), "a window opens inside a host's");
    destroy(host);
    child.close();
    check(!child.isOpen(), "the host destroys its own and then says close");

    host = hostWindow();
    openIn(host);
    destroy(host);
    dial.setValue(0.9f, false);
    dial.repaint();
    child.renderIfDirty();
    child.setLogicalSize(150.0f, 90.0f);
    child.setVisible(false);
    child.setClipboardText("x");
    std::string pasted;
    child.getClipboardText(&pasted);
    check(true, "or paints, resizes, hides and copies in between");
    child.processEvents();
    check(!child.isOpen() && child.handle() == nullptr, "once it hears, it is not open");
    dial.repaint();
    child.processEvents();
    pollfd wire{child.connectionFd(), POLLIN, 0};
    check(wire.fd >= 0 && poll(&wire, 1, 20) == 0, "and leaves nothing unread for a host to spin on");
    child.close();

    host = hostWindow();
    destroy(host);
    check(!openIn(host), "a window that is already gone cannot be opened in");
    host = hostWindow();
    check(openIn(host), "and the next one can");
    child.close();
    destroy(host);
    page4.removeChild(&dial);
  }

  // The handler is the host's and is only borrowed.
  {
    static int heard = 0;
    const auto hosts = +[](::Display*, XErrorEvent*) { return ++heard; };
    const XErrorHandler before = XSetErrorHandler(hosts);
    ::Display* second = XOpenDisplay(nullptr);
    ::Display* third = XOpenDisplay(nullptr);
    const auto offend = [](::Display* on) { XMapWindow(on, 1); }; // no window is number 1
    {
      x11::ErrorTrap outer(poster);
      x11::ErrorTrap inner(second);
      offend(poster);
      offend(second);
      offend(third);
      XSync(third, 0);
      XSync(poster, 0);
      check(inner.failed() && outer.failed(), "two traps at once each catch their own connection's");
    }
    check(heard == 1, "an error on somebody else's reaches the handler that was there");
    check(XSetErrorHandler(before) == hosts, "which is back in its place afterwards");
    XCloseDisplay(second);
    XCloseDisplay(third);
  }

  XCloseDisplay(poster);
  XCloseDisplay(probe);
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) std::printf("SONORE X11 WINDOW TEST PASSED\n");
  return g_failures == 0 ? 0 : 1;
}

#endif // SONORE_X11_HEADERS
