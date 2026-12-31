// SPDX-License-Identifier: Apache-2.0
// XEmbedComponent against a real X server: another program's window inside one
// of ours. This test is both sides. The program that is embedded is a second
// connection, which is all another process is to the server.
//
// Each case is a process of its own. A request about a window that is gone is
// an X error, and Xlib's answer to one nobody handles is exit() -- in a plugin,
// the host's -- so "still running" is part of what is checked.
//
// It skips where there is no display.
#include <sonore/gfx/document_window.h>
#include <sonore/gfx/native_embed.h>
#include <sonore/gfx/widgets.h>
#include <sonore/message_manager.h>

#include <cstdio>

#if !defined(SONORE_X11_HEADERS)
int main() {
  std::printf("---- SKIPPED: built without <X11/Xlib.h> ----\n");
  return 0;
}
#else

#include <X11/Xlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <memory>
#include <vector>

using namespace sonore;
using namespace sonore::gfx;

// Xlib's names for these are macros, and the SDK has a KeyPress of its own.
static constexpr int kPress = 2, kRelease = 3;

static int g_failures = 0;
static void check(bool ok, const char* what) {
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
  std::fflush(stdout);
}

static void pump(int ms = 150) { MessageManager::getInstance()->runDispatchLoopUntil(ms); }

/** The other program: its connection and its window. */
struct Client {
  ::Display* d = nullptr;
  ::Window w = 0;
  std::vector<long> told;    // the _XEMBED messages it was sent
  std::vector<unsigned> keys; // the key codes it was sent
  std::vector<unsigned> releases;

  explicit Client(int width = 40, int height = 30) {
    d = XOpenDisplay(nullptr);
    w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, (unsigned) width, (unsigned) height, 0, 0, 0);
    XSelectInput(d, w, KeyPressMask | KeyReleaseMask | StructureNotifyMask);
    XSync(d, False);
  }
  ~Client() { XCloseDisplay(d); }

  void info(long flags) {
    const ::Atom a = XInternAtom(d, "_XEMBED_INFO", False);
    const long data[2] = {0, flags};
    XChangeProperty(d, w, a, a, 32, PropModeReplace, (const unsigned char*) data, 2);
    XSync(d, False);
  }
  void read() {
    XSync(d, False);
    const ::Atom xembed = XInternAtom(d, "_XEMBED", False);
    while (XPending(d) > 0) {
      ::XEvent e;
      XNextEvent(d, &e);
      if (e.type == ClientMessage && e.xclient.message_type == xembed) told.push_back(e.xclient.data.l[1]);
      if (e.type == kPress) keys.push_back(e.xkey.keycode);
      if (e.type == kRelease) releases.push_back(e.xkey.keycode);
    }
  }
  bool wasTold(long message) {
    read();
    for (long m : told)
      if (m == message) return true;
    return false;
  }
  ::Window parent() const { return parentOf(w); }
  ::Window parentOf(::Window of) const {
    ::Window root = 0, up = 0, *children = nullptr;
    unsigned n = 0;
    if (!XQueryTree(d, of, &root, &up, &children, &n)) return 0;
    if (children) XFree(children);
    return up;
  }
  ::Window root() const { return DefaultRootWindow(d); }
  bool exists() const { return parent() != 0; }
  ::XWindowAttributes attributes() const {
    ::XWindowAttributes a{};
    XGetWindowAttributes(d, w, &a);
    return a;
  }
};

static int ignoreErrors(::Display*, ::XErrorEvent*) { return 0; }

struct Host {
  DocumentWindow window{"XEmbed host", Colour(0, 0, 0), DocumentWindow::allButtons};
  Component content;
  Host(float x = 20.0f) {
    window.setContentNonOwned(&content, false);
    window.setWindowBounds(Rect(x, 20.0f, 400.0f, 300.0f));
    window.setVisible(true);
    window.getContentHandle();
  }
  ::Window peer() { return (::Window) (uintptr_t) window.getContentHandle(); }
};

static void embedded() {
  Client c;
  Host h;
  XEmbedComponent x((unsigned long) c.w);
  h.content.addChild(&x);
  x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
  pump();
  const float s = h.window.getPeer().scale();
  check(c.parentOf(c.parent()) == h.peer(), "a client given by id goes into a socket in the component's window");
  const ::XWindowAttributes a = c.attributes();
  check(a.width == std::lround(120 * s) && a.height == std::lround(60 * s), "at the component's size");
  check(a.map_state == IsViewable, "shown, having no _XEMBED_INFO that says otherwise");
  check(c.wasTold(0) && c.wasTold(1), "and told that it is embedded, in an active window");
  x.setVisible(false);
  pump();
  check(c.attributes().map_state != IsViewable, "hidden with the component");
  x.setVisible(true);
  pump();
  check(c.attributes().map_state == IsViewable, "and shown with it");
  x.removeClient();
  pump();
  check(c.parent() == c.root(), "removeClient() gives the window back to the root");
}

static void removedAtOnce() {
  Client c;
  Host h;
  XEmbedComponent x((unsigned long) c.w);
  h.content.addChild(&x);
  x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
  x.getHostWindowID();
  x.removeClient(); // before the loop has seen that it went in
  pump();
  check(c.parent() == c.root(), "a client removed straight after it went in stays out");
  XEmbedComponent y((unsigned long) c.w);
  y.removeClient(); // before it is in any window
  h.content.addChild(&y);
  y.setBounds(Rect(10.0f, 80.0f, 120.0f, 60.0f));
  pump();
  check(c.parent() == c.root(), "and so does one removed before there was a window to go into");
}

static void plugged() {
  Client c;
  Host h;
  XEmbedComponent x;
  h.content.addChild(&x);
  x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
  const ::Window socket = (::Window) x.getHostWindowID();
  check(socket != 0 && c.parentOf(socket) == h.peer(), "getHostWindowID() is a socket in the component's window");
  XReparentWindow(c.d, c.w, socket, 0, 0);
  XSync(c.d, False);
  pump();
  check(c.wasTold(0), "a client that puts itself into it is told that it is embedded");
  const float s = h.window.getPeer().scale();
  check(c.attributes().width == std::lround(120 * s), "and gets the component's size");
}

static void mappedByFlag() {
  Client c;
  c.info(0);
  Host h;
  XEmbedComponent x((unsigned long) c.w);
  h.content.addChild(&x);
  x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
  pump();
  check(c.attributes().map_state == IsUnmapped, "a client whose _XEMBED_INFO says it is not ready is not shown");
  c.info(1);
  pump();
  check(c.attributes().map_state == IsViewable, "it is shown when it says that it is");
  c.info(0);
  pump();
  check(c.attributes().map_state == IsUnmapped, "and hidden when it takes that back");
}

static void otherWindow() {
  Client c;
  Host first, second(440.0f);
  XEmbedComponent x((unsigned long) c.w);
  first.content.addChild(&x);
  x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
  pump();
  first.content.removeChild(&x);
  second.content.addChild(&x);
  pump();
  XSetErrorHandler(&ignoreErrors);
  check(c.exists(), "the client is still there after its component moved to another window");
  check(c.exists() && c.parentOf(c.parent()) == second.peer(), "and is in that one");
  check(c.exists() && c.attributes().map_state == IsViewable, "and shows");
}

static void windowClosed() {
  Client c;
  XEmbedComponent x((unsigned long) c.w);
  {
    Host h;
    h.content.addChild(&x);
    x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
    pump();
    h.content.removeChild(&x);
  }
  pump(50);
  XSetErrorHandler(&ignoreErrors);
  check(c.exists(), "closing the window leaves the client alive");
  Host again;
  again.content.addChild(&x);
  pump();
  check(c.exists() && c.parentOf(c.parent()) == again.peer(), "and it goes into the next one");
}

/** A plugin's editor: a window of the host's, ours in it, and nothing running
 *  but the editor's own clock. */
struct Editor {
  ::Display* d = XOpenDisplay(nullptr);
  ::Window hosts = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 500, 400, 0, 0, 0);
  Component content;
  NativeWindowX11 window;
  Editor() {
    XMapWindow(d, hosts);
    XSync(d, False);
    open();
  }
  ~Editor() {
    window.close();
    XCloseDisplay(d);
  }
  void open() { window.open((void*) (uintptr_t) hosts, content, 400, 300); }
  ::Window peer() { return (::Window) (uintptr_t) window.handle(); }
};

static void inAnEditor() {
  Client c;
  Editor editor, another;
  XEmbedComponent x((unsigned long) c.w);
  editor.content.addChild(&x);
  x.setBounds(Rect(10.0f, 20.0f, 120.0f, 60.0f));
  const auto tick = [&] {
    editor.window.processEvents();
    x.updateBounds();
  };
  tick();
  check(c.parent() == c.root(), "in an editor, a client waits to be told which window it is");
  x.setParentWindow(editor.window.handle());
  tick();
  check(c.parentOf(c.parent()) == editor.peer() && c.attributes().map_state == IsViewable,
        "and goes into the one it is given, and shows");
  const float s = editor.window.scale();
  editor.window.setScale(2.0f * s); // the host's word, whatever the desktop's is
  tick();
  ::XWindowAttributes socket{};
  XGetWindowAttributes(c.d, c.parent(), &socket);
  check(socket.x == std::lround(20 * s) && socket.y == std::lround(40 * s) && socket.width == std::lround(240 * s) &&
            c.attributes().width == std::lround(240 * s) && c.attributes().height == std::lround(120 * s),
        "at the scale the host gave the editor");
  c.info(0);
  tick();
  check(c.attributes().map_state == IsUnmapped, "what the client says is heard on the editor's clock");
  c.info(1);
  tick();

  another.window.close();
  check(c.exists() && c.parentOf(c.parent()) == editor.peer(), "another editor closing is nothing to it");
  editor.window.close();
  XSetErrorHandler(&ignoreErrors);
  check(c.exists() && c.parent() == c.root() && c.attributes().map_state == IsUnmapped,
        "its own closing leaves the client alive, hidden, and the root's again");
  x.updateBounds();
  check(c.exists() && c.parent() == c.root(), "where it stays while there is no editor");
  editor.open();
  x.setParentWindow(editor.window.handle());
  tick();
  check(c.exists() && c.parentOf(c.parent()) == editor.peer() && c.attributes().map_state == IsViewable,
        "and it goes into the next one");
  editor.content.removeChild(&x);
}

/** A host may destroy its own window first and close the editor after. The
 *  server gives the next window the same id as a rule. */
static void hostGoesFirst() {
  XSetErrorHandler(&ignoreErrors);
  Client c;
  auto first = std::make_unique<Editor>();
  XEmbedComponent x;
  first->content.addChild(&x);
  x.setBounds(Rect(10.0f, 20.0f, 120.0f, 60.0f));
  x.setParentWindow(first->window.handle());
  const auto socket = [&] { return (::Window) x.getHostWindowID(); };
  void* const gone = first->window.handle();
  check(c.parentOf(socket()) == first->peer(), "a socket in an editor");
  XDestroyWindow(first->d, first->hosts);
  XSync(first->d, False);
  first->window.processEvents();
  check(!first->window.isOpen() && gfx::detail::peerScale(gone) == 0.0f,
        "whose host destroys it: it is not one of the open windows any more");
  first->content.removeChild(&x);
  first.reset();

  Editor next;
  next.content.addChild(&x);
  const float s = next.window.scale();
  next.window.setScale(2.0f * s);
  x.setParentWindow(next.window.handle());
  ::XWindowAttributes a{};
  check(c.parentOf(socket()) == next.peer() && XGetWindowAttributes(c.d, socket(), &a) &&
            a.width == std::lround(240 * s),
        "and there is a new one in the next editor, at that one's scale");
  next.content.removeChild(&x);
}

static void clientDies() {
  Host h;
  XEmbedComponent x;
  h.content.addChild(&x);
  x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
  {
    Client c;
    XReparentWindow(c.d, c.w, (::Window) x.getHostWindowID(), 0, 0);
    XSync(c.d, False);
    pump();
  }
  // Gone, and we have not been told: the loop has not run.
  x.setBounds(Rect(10.0f, 10.0f, 130.0f, 70.0f));
  x.focusGained();
  x.removeClient();
  pump();
  check(true, "a client that quits does not take this program with it");

  Client dead;
  const unsigned long id = (unsigned long) dead.w;
  XDestroyWindow(dead.d, dead.w);
  XSync(dead.d, False);
  XEmbedComponent y(id);
  h.content.addChild(&y);
  y.setBounds(Rect(150.0f, 10.0f, 50.0f, 50.0f));
  pump();
  check(true, "nor does the id of a window that is not there");
  Client live;
  XReparentWindow(live.d, live.w, (::Window) y.getHostWindowID(), 0, 0);
  XSync(live.d, False);
  pump();
  check(live.wasTold(0), "and the socket takes another client afterwards");
}

static void typedInto() {
  Client c;
  Host h;
  XEmbedComponent x((unsigned long) c.w);
  h.content.addChild(&x);
  x.setBounds(Rect(10.0f, 10.0f, 120.0f, 60.0f));
  pump();
  if (MouseRouter* router = routerFor(&x)) router->setFocus(&x);
  check(c.wasTold(4), "the focus reaches the client as XEMBED_FOCUS_IN");
  const unsigned code = XKeysymToKeycode(c.d, 'a');
  for (int type : {kPress, kRelease}) {
    ::XEvent e{};
    e.xkey.type = type;
    e.xkey.window = h.peer();
    e.xkey.root = c.root();
    e.xkey.same_screen = True;
    e.xkey.keycode = code;
    XSendEvent(c.d, h.peer(), False, NoEventMask, &e);
  }
  XSync(c.d, False);
  pump();
  c.read();
  check(c.keys.size() == 1 && c.keys[0] == code, "a key pressed in our window goes to the client that has the focus");
  check(c.releases.size() == 1 && c.releases[0] == code, "and so does its release");
  Component next;
  next.setWantsKeyboardFocus(true);
  h.content.addChild(&next);
  next.setBounds(Rect(10.0f, 100.0f, 50.0f, 20.0f));
  ::XEvent e{};
  e.xclient.type = ClientMessage;
  e.xclient.window = c.parent();
  e.xclient.message_type = XInternAtom(c.d, "_XEMBED", False);
  e.xclient.format = 32;
  e.xclient.data.l[1] = 6; // XEMBED_FOCUS_NEXT
  XSendEvent(c.d, c.parent(), False, NoEventMask, &e);
  XSync(c.d, False);
  pump();
  check(next.hasKeyboardFocus(), "a client that tabs past its last field gives the focus back");
  check(c.wasTold(5), "and is told that it has lost it");
}

/** Counts, so that two sizes that chase each other are seen to. */
struct Resizable : XEmbedComponent {
  int sizes = 0;
  explicit Resizable(::Window client) : XEmbedComponent((unsigned long) client, true, true) {}
  Resizable() : XEmbedComponent(true, true) {}
  void resized() override {
    ++sizes;
    XEmbedComponent::resized();
  }
};

static void sizesItself() {
  Host h;
  const float s = h.window.getPeer().scale();
  const auto near_ = [](float a, float b) { return std::fabs(a - b) < 0.6f; };
  Client c(150, 90);
  {
    Resizable x(c.w);
    h.content.addChild(&x);
    x.setBounds(Rect(10.0f, 10.0f, 60.0f, 40.0f));
    pump();
    check(near_(x.bounds().w, 150 / s) && near_(x.bounds().h, 90 / s) && c.attributes().width == 150,
          "the component takes the size the client comes with");
    XResizeWindow(c.d, c.w, 200, 100);
    XSync(c.d, False);
    pump();
    check(near_(x.bounds().w, 200 / s) && near_(x.bounds().h, 100 / s) && c.attributes().width == 200,
          "and the one it gives itself");
    x.sizes = 0;
    x.setSize(220.0f, 120.0f);
    x.setSize(240.0f, 130.0f);
    x.setSize(260.0f, 140.0f);
    pump();
    std::printf("  ---- three sizes were %d ----\n", x.sizes);
    check(x.sizes == 3 && x.bounds().w == 260.0f && c.attributes().width == std::lround(260 * s),
          "three sizes given in a row are three, and the last is kept by both");
    Host second(440.0f);
    h.content.removeChild(&x);
    x.setSize(100.0f, 50.0f);
    second.content.addChild(&x);
    pump();
    check(x.bounds().w == 100.0f && c.attributes().width == std::lround(100 * s),
          "a client taken to another window comes with no size of its own");
  }
  Client bare(150, 90);
  Resizable y(bare.w);
  h.content.addChild(&y);
  pump();
  check(near_(y.bounds().w, 150 / s) && bare.attributes().width == 150 && bare.attributes().map_state == IsViewable,
        "a component with no size has the client's, and shows it");
  Client plug(130, 70);
  Resizable z;
  h.content.addChild(&z);
  z.setBounds(Rect(10.0f, 150.0f, 60.0f, 40.0f));
  XReparentWindow(plug.d, plug.w, (::Window) z.getHostWindowID(), 0, 0);
  XSync(plug.d, False);
  pump();
  check(near_(z.bounds().w, 130 / s) && plug.attributes().width == 130, "and so with one that comes by itself");
}

static int run(const char* name, void (*what)()) {
  std::printf("-- %s --\n", name);
  std::fflush(stdout);
  const pid_t child = fork();
  if (child == 0) {
    alarm(60);
    MessageManager::getInstance();
    what();
    std::fflush(stdout);
    _exit(g_failures > 100 ? 100 : g_failures);
  }
  int status = 0;
  waitpid(child, &status, 0);
  // Xlib's own exit() is 1 too: the message it prints says which.
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    std::printf("  FAIL (%s: exit %d, signal %d)\n", name, WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return 1;
  }
  return 0;
}

int main() {
  ::Display* d = XOpenDisplay(nullptr);
  if (!d) {
    std::printf("---- SKIPPED: no X display ----\n");
    return 0;
  }
  XCloseDisplay(d);
  int failed = 0;
  failed += run("a client handed over", embedded);
  failed += run("removed at once", removedAtOnce);
  failed += run("a client that comes by itself", plugged);
  failed += run("XEMBED_MAPPED", mappedByFlag);
  failed += run("another window", otherWindow);
  failed += run("the window closes", windowClosed);
  failed += run("a plugin's editor", inAnEditor);
  failed += run("the editor's host goes first", hostGoesFirst);
  failed += run("the client goes away", clientDies);
  failed += run("the keyboard", typedInto);
  failed += run("a client that sizes itself", sizesItself);
  std::printf(failed ? "%d CASE(S) FAILED\n" : "all cases pass\n", failed);
  return failed ? 1 : 0;
}
#endif
