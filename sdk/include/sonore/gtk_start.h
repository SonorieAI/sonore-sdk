// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: starting GTK inside a program that is not a GTK program.
//
// GTK is written for an application that starts it first and is built around
// it. A plugin starts it in somebody else's process, and there four of the
// things it does by default are somebody else's business:
//
//  - It opens a WAYLAND display where there is one. A plugin's parent is an X11
//    window, and a GtkPlug made without X11 is a crash and not an error.
//  - It sets the LOCALE of the whole process to the user's. The host and every
//    other plugin in it then print "0,5" where they printed "0.5".
//  - It ends the PROCESS on an X error it did not expect. A host that closes the
//    window around an editor before the editor is one.
//  - It ends the process if another GTK is there already.
//
// One place, because the web editor and the file dialog both start it and only
// the first to do so has a say.
#pragma once

#if defined(__linux__)

#include <dlfcn.h>

namespace sonore {
namespace gtk {

/** Is there a GTK in this process that GTK 3 cannot live beside? To be asked
 *  BEFORE loading it: once it is there its names are mixed with the others. */
inline bool anotherGtkIsLoaded() {
  // The first is what GTK 3 itself looks for, and aborts on. The second is a
  // name only GTK 4 has.
  return dlsym(RTLD_DEFAULT, "gtk_progress_get_type") != nullptr ||
         dlsym(RTLD_DEFAULT, "gtk_widget_snapshot_child") != nullptr;
}

/** [main-thread] What start() does once GTK is up, or null. GDK has by then put
 *  an X I/O error handler of its own in place of the program's, which ends the
 *  process on the spot when the X server goes: a program with something to save
 *  first puts its own back here. */
inline void (*&onceStarted())() {
  static void (*call)() = nullptr;
  return call;
}

/**
 * [main-thread] Start GTK, or find it started. `gtk` is the open library.
 *
 * With `embedding`, false as well when it is running on anything but X11: there
 * is then no window it could put inside a host's.
 */
inline bool start(void* gtk, bool embedding) {
  if (!gtk) return false;
  // A library's own dependencies are searched with it, so GDK and GObject are
  // found through the one handle.
  const auto sym = [gtk](const char* name) { return dlsym(gtk, name); };
  const auto init = (int (*)(int*, char***)) sym("gtk_init_check");
  const auto display = (void* (*) ()) sym("gdk_display_get_default");
  if (!init || !display) return false;

  // A host may keep its GTK to itself, where dlsym does not see it. The type
  // names are one list for the whole process all the same.
  const auto typeNamed = (unsigned long (*)(const char*)) sym("g_type_from_name");
  const auto widgetType = (unsigned long (*)()) sym("gtk_widget_get_type");
  if (typeNamed && widgetType) {
    const unsigned long taken = typeNamed("GtkWidget");
    if (taken != 0 && widgetType() != taken) return false;
  }

  if (!display()) { // nobody has started it: these are ours to say
    if (const auto keepLocale = (void (*)()) sym("gtk_disable_setlocale")) keepLocale();
    if (const auto allow = (void (*)(const char*)) sym("gdk_set_allowed_backends"))
      allow(embedding ? "x11" : "x11,*");
  }
  if (!init(nullptr, nullptr)) return false;
  if (onceStarted()) onceStarted()();

  void* const opened = display();
  const auto isA = (int (*)(void*, unsigned long)) sym("g_type_check_instance_is_a");
  const auto x11Type = (unsigned long (*)()) sym("gdk_x11_display_get_type");
  const bool x11 = opened && isA && x11Type && isA(opened, x11Type()) != 0;
  if (x11) {
    // Taken once and never given back. Inside it an X error is a request that
    // did nothing, which is what it is everywhere but in GDK.
    static const bool trapped = [&] {
      const auto trap = (void (*)(void*)) sym("gdk_x11_display_error_trap_push");
      if (trap) trap(opened);
      return trap != nullptr;
    }();
    (void) trapped;
  }
  return x11 || !embedding;
}

} // namespace gtk
} // namespace sonore

#endif // __linux__
