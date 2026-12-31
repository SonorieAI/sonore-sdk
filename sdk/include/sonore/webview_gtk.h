// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the Linux webview backend (GTK3 + WebKitGTK).
//
// Mirrors webview_win32.h: a child window the host embeds, a webview inside it,
// the `window.sonore` bridge injected before page script, and a ~30 Hz timer
// pushing parameters and meters into the page.
//
// Linux specifics that shape this file:
//
//  - CLAP's X11 embedding hands us a raw X window id, and GTK plugs into it
//    through gtk_plug_new(). A GtkPlug is the standard XEmbed client: it is
//    what makes the plugin's widgets live inside the host's window rather than
//    floating.
//
//  - WebKitGTK ships as webkit2gtk-4.1 (libsoup3) on current distros and 4.0
//    (libsoup2) on older ones, and the two CANNOT be loaded into one process
//    together. Rather than link either, everything is resolved with dlopen at
//    runtime, newest first: a plugin binary then runs on both, and a host that
//    already pulled in the other version does not crash us. Linking directly is
//    how a plugin ends up refusing to load on half the distros in the world.
//
//  - Same reason GTK itself is dlopened: hosts vary in what they already have.
//
// When nothing can be loaded the plugin says so instead of showing a blank box.
#pragma once

#if defined(__linux__)

#include <dlfcn.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <type_traits>

#include "gtk_start.h"
#include "gui.h"
#include "path_io.h"

namespace sonore {
namespace gtk {

// ── Minimal GLib/GTK/WebKit surface, declared rather than #included ──────────
// Only what this file calls. Declaring it keeps the SDK free of a build-time
// dependency on GTK headers, which a plugin author on another distro may not
// have, and every symbol is resolved at runtime anyway.
using GtkWidgetPtr = void*;
using GObjectPtr = void*;

struct Api {
  // GTK
  void* library = nullptr; // what gtk::start() asks for
  void* (*gtk_widget_get_window)(GtkWidgetPtr) = nullptr;
  int (*gtk_widget_get_scale_factor)(GtkWidgetPtr) = nullptr;
  void (*webkit_web_view_set_zoom_level)(GtkWidgetPtr, double) = nullptr;
  unsigned long (*gdk_x11_window_get_xid)(void*) = nullptr;
  void* (*gdk_x11_get_default_xdisplay)() = nullptr;
  int (*XMapWindow)(void*, unsigned long) = nullptr;
  int (*XResizeWindow)(void*, unsigned long, unsigned, unsigned) = nullptr;
  int (*XFlush)(void*) = nullptr;
  int (*XSendEvent)(void*, unsigned long, int, long, void*) = nullptr;
  unsigned long (*XDefaultRootWindow)(void*) = nullptr;
  int (*gtk_window_has_toplevel_focus)(GtkWidgetPtr) = nullptr;
  int (*gdk_event_get_keycode)(const void*, unsigned short*) = nullptr;
  int (*gdk_event_get_state)(const void*, unsigned*) = nullptr;
  unsigned (*gdk_event_get_time)(const void*) = nullptr;
  int (*gdk_event_get_keyval)(const void*, unsigned*) = nullptr;
  void (*webkit_web_view_execute_editing_command)(GtkWidgetPtr, const char*) = nullptr;
  char** (*gtk_selection_data_get_uris)(const void*) = nullptr;
  char* (*g_filename_from_uri)(const char*, char**, void**) = nullptr;
  void (*g_strfreev)(char**) = nullptr;
  void (*gdk_error_trap_push)() = nullptr;
  void (*gdk_error_trap_pop_ignored)() = nullptr;
  GtkWidgetPtr (*gtk_plug_new)(unsigned long) = nullptr;
  unsigned long (*gtk_plug_get_id)(GtkWidgetPtr) = nullptr;
  void (*gtk_widget_show_all)(GtkWidgetPtr) = nullptr;
  void (*gtk_widget_hide)(GtkWidgetPtr) = nullptr;
  void (*gtk_widget_destroy)(GtkWidgetPtr) = nullptr;
  void (*gtk_container_add)(GtkWidgetPtr, GtkWidgetPtr) = nullptr;
  void (*gtk_widget_set_size_request)(GtkWidgetPtr, int, int) = nullptr;
  GtkWidgetPtr (*gtk_label_new)(const char*) = nullptr;
  int (*gtk_events_pending)() = nullptr;
  void (*gtk_main_iteration_do)(int) = nullptr;
  // Standalone windows (the plugin editors only ever embed via GtkPlug).
  GtkWidgetPtr (*gtk_window_new)(int) = nullptr;
  void (*gtk_window_set_title)(GtkWidgetPtr, const char*) = nullptr;
  void (*gtk_window_set_default_size)(GtkWidgetPtr, int, int) = nullptr;
  void (*gtk_main)() = nullptr;
  void (*gtk_main_quit)() = nullptr;

  // GLib
  unsigned (*g_timeout_add)(unsigned, int (*)(void*), void*) = nullptr;
  int (*g_source_remove)(unsigned) = nullptr;
  int (*g_main_context_iteration)(void*, int) = nullptr;
  void* (*g_object_ref)(GObjectPtr) = nullptr;
  void (*g_signal_handler_disconnect)(GObjectPtr, unsigned long) = nullptr;
  unsigned long (*g_signal_connect_data)(GObjectPtr, const char*, void (*)(),
                                         void*, void*, int) = nullptr;
  void (*g_free)(void*) = nullptr;

  // WebKit
  GtkWidgetPtr (*webkit_web_view_new)() = nullptr;
  void (*webkit_web_view_load_html)(GtkWidgetPtr, const char*, const char*) = nullptr;
  void (*webkit_web_view_run_javascript)(GtkWidgetPtr, const char*, void*, void*, void*) = nullptr;
  GObjectPtr (*webkit_web_view_get_user_content_manager)(GtkWidgetPtr) = nullptr;
  GObjectPtr (*webkit_user_script_new)(const char*, int, int, const char* const*,
                                       const char* const*) = nullptr;
  void (*webkit_user_script_unref)(GObjectPtr) = nullptr;
  void (*webkit_user_content_manager_add_script)(GObjectPtr, GObjectPtr) = nullptr;
  int (*webkit_user_content_manager_register_script_message_handler)(GObjectPtr,
                                                                     const char*) = nullptr;
  GObjectPtr (*webkit_javascript_result_get_js_value)(void*) = nullptr;
  char* (*jsc_value_to_string)(GObjectPtr) = nullptr;
  GObjectPtr (*webkit_web_view_get_settings)(GtkWidgetPtr) = nullptr;
  void (*webkit_settings_set_enable_developer_extras)(GObjectPtr, int) = nullptr;
  void (*webkit_settings_set_enable_write_console_messages_to_stdout)(GObjectPtr, int) = nullptr;
  GObjectPtr (*webkit_navigation_policy_decision_get_navigation_action)(GObjectPtr) = nullptr;
  GObjectPtr (*webkit_navigation_action_get_request)(GObjectPtr) = nullptr;
  const char* (*webkit_uri_request_get_uri)(GObjectPtr) = nullptr;
  void (*webkit_policy_decision_ignore)(GObjectPtr) = nullptr;

  // Serving a page's folder (ui_assets.h) under sonore-ui://. Resolved
  // OPTIONALLY: a WebKitGTK lacking one of them still shows a page that is one
  // string, as every plugin did before there were folders; canServe says
  // whether all of them are there.
  void (*webkit_web_view_load_uri)(GtkWidgetPtr, const char*) = nullptr;
  GtkWidgetPtr (*webkit_web_view_new_with_context)(GObjectPtr) = nullptr;
  GObjectPtr (*webkit_web_context_get_default)() = nullptr;
  GObjectPtr (*webkit_web_context_get_website_data_manager)(GObjectPtr) = nullptr;
  GObjectPtr (*webkit_web_context_new_with_website_data_manager)(GObjectPtr) = nullptr;
  void (*webkit_web_context_register_uri_scheme)(GObjectPtr, const char*, void (*)(GObjectPtr, void*),
                                                 void*, void (*)(void*)) = nullptr;
  GObjectPtr (*webkit_web_context_get_security_manager)(GObjectPtr) = nullptr;
  void (*webkit_security_manager_register_uri_scheme_as_secure)(GObjectPtr, const char*) = nullptr;
  void (*webkit_security_manager_register_uri_scheme_as_cors_enabled)(GObjectPtr, const char*) = nullptr;
  const char* (*webkit_uri_scheme_request_get_uri)(GObjectPtr) = nullptr;
  void (*webkit_uri_scheme_request_finish)(GObjectPtr, GObjectPtr, long long, const char*) = nullptr;
  void (*webkit_uri_scheme_request_finish_error)(GObjectPtr, void*) = nullptr;
  // 2.36 and later: a real 404 instead of a load error. Optional on top.
  GObjectPtr (*webkit_uri_scheme_response_new)(GObjectPtr, long long) = nullptr;
  void (*webkit_uri_scheme_response_set_status)(GObjectPtr, unsigned, const char*) = nullptr;
  void (*webkit_uri_scheme_request_finish_with_response)(GObjectPtr, GObjectPtr) = nullptr;
  // The part of a file a player asks for (uiRangeFor). 2.36 and later, with
  // the libsoup WebKit itself is linked to. Optional: without, all of it.
  void* (*webkit_uri_scheme_request_get_http_headers)(GObjectPtr) = nullptr;
  void (*webkit_uri_scheme_response_set_http_headers)(GObjectPtr, void*) = nullptr;
  void (*webkit_uri_scheme_response_set_content_type)(GObjectPtr, const char*) = nullptr;
  const char* (*soup_message_headers_get_one)(void*, const char*) = nullptr;
  void* (*soup_message_headers_new)(int) = nullptr;
  void (*soup_message_headers_append)(void*, const char*, const char*) = nullptr;
  void (*webkit_settings_set_enable_webgl)(GObjectPtr, int) = nullptr;
  void (*webkit_settings_set_default_charset)(GObjectPtr, const char*) = nullptr;
  GObjectPtr (*g_memory_input_stream_new_from_data)(const void*, long, void (*)(void*)) = nullptr;
  void (*g_object_unref)(GObjectPtr) = nullptr;
  void* (*g_error_new_literal)(unsigned, int, const char*) = nullptr;
  void (*g_error_free)(void*) = nullptr;
  unsigned (*g_quark_from_static_string)(const char*) = nullptr;
  bool canServe = false;
  bool canServeParts = false;

  bool ok = false;
  std::string error;
};

/** Load a symbol, recording the first miss so the failure names itself. */
template <typename Fn>
inline void bind(void* lib, const char* name, Fn* out, Api* api) {
  if (!api->error.empty()) return;
  void* sym = dlsym(lib, name);
  if (!sym) {
    api->error = std::string("missing symbol: ") + name;
    return;
  }
  *out = reinterpret_cast<Fn>(sym);
}

/** A symbol that may be missing: no error, just a null. */
template <typename Fn>
inline void bindOptional(void* lib, const char* name, Fn* out) {
  if (void* sym = lib ? dlsym(lib, name) : nullptr) *out = reinterpret_cast<Fn>(sym);
}

/** Resolve GTK + WebKit once per process. */
inline Api& api() {
  static Api a = [] {
    Api api;
    if (anotherGtkIsLoaded()) {
      api.error = "this program uses another version of GTK";
      return api;
    }
    // Versioned sonames only: the unversioned .so lives in -dev packages, which
    // a user's machine has no reason to have installed.
    void* gtk = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_GLOBAL);
    if (!gtk) {
      api.error = "libgtk-3.so.0 is not available";
      return api;
    }
    void* gobj = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
    void* glib = dlopen("libglib-2.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
    if (!gobj || !glib) {
      api.error = "glib/gobject are not available";
      return api;
    }
    // 4.1 (libsoup3) first, then 4.0. The two must never share a process, so
    // whichever loads first is the one this plugin uses for its lifetime.
    void* wk = dlopen("libwebkit2gtk-4.1.so.0", RTLD_LAZY | RTLD_GLOBAL);
    if (!wk) wk = dlopen("libwebkit2gtk-4.0.so.37", RTLD_LAZY | RTLD_GLOBAL);
    if (!wk) wk = dlopen("libwebkit2gtk-4.0.so.18", RTLD_LAZY | RTLD_GLOBAL);
    if (!wk) {
      api.error = "WebKitGTK is not installed (libwebkit2gtk-4.1 or 4.0)";
      return api;
    }

    api.library = gtk;
    bind(gtk, "gtk_widget_get_window", &api.gtk_widget_get_window, &api);
    bind(gtk, "gtk_widget_get_scale_factor", &api.gtk_widget_get_scale_factor, &api);
    bind(gtk, "gtk_plug_new", &api.gtk_plug_new, &api);
    bind(gtk, "gtk_plug_get_id", &api.gtk_plug_get_id, &api);
    bind(gtk, "gtk_widget_show_all", &api.gtk_widget_show_all, &api);
    bind(gtk, "gtk_widget_hide", &api.gtk_widget_hide, &api);
    bind(gtk, "gtk_widget_destroy", &api.gtk_widget_destroy, &api);
    bind(gtk, "gtk_container_add", &api.gtk_container_add, &api);
    bind(gtk, "gtk_widget_set_size_request", &api.gtk_widget_set_size_request, &api);
    bind(gtk, "gtk_label_new", &api.gtk_label_new, &api);
    bind(gtk, "gtk_events_pending", &api.gtk_events_pending, &api);
    bind(gtk, "gtk_main_iteration_do", &api.gtk_main_iteration_do, &api);
    bind(gtk, "gtk_window_new", &api.gtk_window_new, &api);
    bind(gtk, "gtk_window_set_title", &api.gtk_window_set_title, &api);
    bind(gtk, "gtk_window_set_default_size", &api.gtk_window_set_default_size, &api);
    bind(gtk, "gtk_main", &api.gtk_main, &api);
    bind(gtk, "gtk_main_quit", &api.gtk_main_quit, &api);

    bind(glib, "g_timeout_add", &api.g_timeout_add, &api);
    bind(glib, "g_source_remove", &api.g_source_remove, &api);
    // Through GTK's own dependencies, and only an editor in a host's window needs
    // them: a GTK built without X11 still has a standalone app to show.
    bindOptional(gtk, "gdk_x11_window_get_xid", &api.gdk_x11_window_get_xid);
    bindOptional(gtk, "gdk_x11_get_default_xdisplay", &api.gdk_x11_get_default_xdisplay);
    bindOptional(gtk, "XSendEvent", &api.XSendEvent);
    bindOptional(gtk, "XDefaultRootWindow", &api.XDefaultRootWindow);
    bindOptional(gtk, "gtk_window_has_toplevel_focus", &api.gtk_window_has_toplevel_focus);
    bindOptional(gtk, "gdk_event_get_keycode", &api.gdk_event_get_keycode);
    bindOptional(gtk, "gdk_event_get_state", &api.gdk_event_get_state);
    bindOptional(gtk, "gdk_event_get_time", &api.gdk_event_get_time);
    bindOptional(gtk, "gdk_event_get_keyval", &api.gdk_event_get_keyval);
    bindOptional(wk, "webkit_web_view_execute_editing_command", &api.webkit_web_view_execute_editing_command);
    bindOptional(gtk, "gtk_selection_data_get_uris", &api.gtk_selection_data_get_uris);
    bindOptional(gtk, "g_filename_from_uri", &api.g_filename_from_uri);
    bindOptional(gtk, "g_strfreev", &api.g_strfreev);
    bindOptional(gtk, "gdk_error_trap_push", &api.gdk_error_trap_push);
    bindOptional(gtk, "gdk_error_trap_pop_ignored", &api.gdk_error_trap_pop_ignored);
    bindOptional(gtk, "XMapWindow", &api.XMapWindow);
    bindOptional(gtk, "XResizeWindow", &api.XResizeWindow);
    bindOptional(gtk, "XFlush", &api.XFlush);
    bind(glib, "g_main_context_iteration", &api.g_main_context_iteration, &api);
    bind(glib, "g_free", &api.g_free, &api);
    bind(gobj, "g_object_ref", &api.g_object_ref, &api);
    bind(gobj, "g_object_unref", &api.g_object_unref, &api);
    bind(gobj, "g_signal_handler_disconnect", &api.g_signal_handler_disconnect, &api);
    bind(gobj, "g_signal_connect_data", &api.g_signal_connect_data, &api);

    bind(wk, "webkit_web_view_new", &api.webkit_web_view_new, &api);
    bind(wk, "webkit_web_view_load_html", &api.webkit_web_view_load_html, &api);
    bind(wk, "webkit_web_view_set_zoom_level", &api.webkit_web_view_set_zoom_level, &api);
    bind(wk, "webkit_web_view_run_javascript", &api.webkit_web_view_run_javascript, &api);
    bind(wk, "webkit_web_view_get_user_content_manager",
         &api.webkit_web_view_get_user_content_manager, &api);
    bind(wk, "webkit_user_script_new", &api.webkit_user_script_new, &api);
    bind(wk, "webkit_user_script_unref", &api.webkit_user_script_unref, &api);
    bind(wk, "webkit_user_content_manager_add_script",
         &api.webkit_user_content_manager_add_script, &api);
    bind(wk, "webkit_user_content_manager_register_script_message_handler",
         &api.webkit_user_content_manager_register_script_message_handler, &api);
    bind(wk, "webkit_javascript_result_get_js_value",
         &api.webkit_javascript_result_get_js_value, &api);
    bind(wk, "jsc_value_to_string", &api.jsc_value_to_string, &api);
    bind(wk, "webkit_web_view_get_settings", &api.webkit_web_view_get_settings, &api);
    bind(wk, "webkit_settings_set_enable_developer_extras",
         &api.webkit_settings_set_enable_developer_extras, &api);
    bind(wk, "webkit_navigation_policy_decision_get_navigation_action",
         &api.webkit_navigation_policy_decision_get_navigation_action, &api);
    bind(wk, "webkit_navigation_action_get_request", &api.webkit_navigation_action_get_request,
         &api);
    bind(wk, "webkit_uri_request_get_uri", &api.webkit_uri_request_get_uri, &api);
    bind(wk, "webkit_policy_decision_ignore", &api.webkit_policy_decision_ignore, &api);

    // GIO is WebKitGTK's own dependency, so it is already loaded by now.
    void* gio = dlopen("libgio-2.0.so.0", RTLD_LAZY | RTLD_GLOBAL);
    bindOptional(wk, "webkit_web_view_load_uri", &api.webkit_web_view_load_uri);
    bindOptional(wk, "webkit_web_view_new_with_context", &api.webkit_web_view_new_with_context);
    bindOptional(wk, "webkit_web_context_get_default", &api.webkit_web_context_get_default);
    bindOptional(wk, "webkit_web_context_get_website_data_manager",
                 &api.webkit_web_context_get_website_data_manager);
    bindOptional(wk, "webkit_web_context_new_with_website_data_manager",
                 &api.webkit_web_context_new_with_website_data_manager);
    bindOptional(wk, "webkit_web_context_register_uri_scheme", &api.webkit_web_context_register_uri_scheme);
    bindOptional(wk, "webkit_web_context_get_security_manager", &api.webkit_web_context_get_security_manager);
    bindOptional(wk, "webkit_security_manager_register_uri_scheme_as_secure",
                 &api.webkit_security_manager_register_uri_scheme_as_secure);
    bindOptional(wk, "webkit_security_manager_register_uri_scheme_as_cors_enabled",
                 &api.webkit_security_manager_register_uri_scheme_as_cors_enabled);
    bindOptional(wk, "webkit_uri_scheme_request_get_uri", &api.webkit_uri_scheme_request_get_uri);
    bindOptional(wk, "webkit_uri_scheme_request_finish", &api.webkit_uri_scheme_request_finish);
    bindOptional(wk, "webkit_uri_scheme_request_finish_error", &api.webkit_uri_scheme_request_finish_error);
    bindOptional(wk, "webkit_uri_scheme_response_new", &api.webkit_uri_scheme_response_new);
    bindOptional(wk, "webkit_uri_scheme_response_set_status", &api.webkit_uri_scheme_response_set_status);
    bindOptional(wk, "webkit_uri_scheme_request_finish_with_response",
                 &api.webkit_uri_scheme_request_finish_with_response);
    bindOptional(wk, "webkit_uri_scheme_request_get_http_headers",
                 &api.webkit_uri_scheme_request_get_http_headers);
    bindOptional(wk, "webkit_uri_scheme_response_set_http_headers",
                 &api.webkit_uri_scheme_response_set_http_headers);
    bindOptional(wk, "webkit_uri_scheme_response_set_content_type",
                 &api.webkit_uri_scheme_response_set_content_type);
    // Looked up in WebKit's handle, which finds them in the libsoup it was
    // linked to: 2 or 3, and the other one's headers are not its own.
    bindOptional(wk, "soup_message_headers_get_one", &api.soup_message_headers_get_one);
    bindOptional(wk, "soup_message_headers_new", &api.soup_message_headers_new);
    bindOptional(wk, "soup_message_headers_append", &api.soup_message_headers_append);
    api.canServeParts = api.webkit_uri_scheme_response_new && api.webkit_uri_scheme_response_set_status &&
                        api.webkit_uri_scheme_request_finish_with_response &&
                        api.webkit_uri_scheme_request_get_http_headers &&
                        api.webkit_uri_scheme_response_set_http_headers &&
                        api.webkit_uri_scheme_response_set_content_type && api.soup_message_headers_get_one &&
                        api.soup_message_headers_new && api.soup_message_headers_append;
    bindOptional(wk, "webkit_settings_set_enable_webgl", &api.webkit_settings_set_enable_webgl);
    bindOptional(wk, "webkit_settings_set_default_charset", &api.webkit_settings_set_default_charset);
    bindOptional(gio, "g_memory_input_stream_new_from_data", &api.g_memory_input_stream_new_from_data);
    bindOptional(glib, "g_error_new_literal", &api.g_error_new_literal);
    bindOptional(glib, "g_error_free", &api.g_error_free);
    bindOptional(glib, "g_quark_from_static_string", &api.g_quark_from_static_string);
    api.canServe = api.webkit_web_view_load_uri && api.webkit_web_view_new_with_context &&
                   api.webkit_web_context_get_default && api.webkit_web_context_get_website_data_manager &&
                   api.webkit_web_context_new_with_website_data_manager &&
                   api.webkit_web_context_register_uri_scheme &&
                   api.webkit_web_context_get_security_manager &&
                   api.webkit_security_manager_register_uri_scheme_as_secure &&
                   api.webkit_security_manager_register_uri_scheme_as_cors_enabled &&
                   api.webkit_uri_scheme_request_get_uri && api.webkit_uri_scheme_request_finish &&
                   api.webkit_uri_scheme_request_finish_error && api.g_memory_input_stream_new_from_data &&
                   api.g_object_unref && api.g_error_new_literal && api.g_error_free &&
                   api.g_quark_from_static_string;

    api.ok = api.error.empty();
    return api;
  }();
  return a;
}

/** Injection time for a user script: at document START, so the bridge exists
 *  before any page script runs (mirrors AddScriptToExecuteOnDocumentCreated). */
constexpr int kInjectAtDocumentStart = 0;
/** WEBKIT_USER_CONTENT_INJECT_TOP_FRAME: the page's own document, not every
 *  frame in it (0 is ALL_FRAMES). */
constexpr int kInjectTopFrameOnly = 1;
/** WebKitPolicyDecisionType. */
constexpr int kPolicyNavigationAction = 0;
constexpr int kPolicyNewWindowAction = 1;

// ── A page's folder, served under sonore-ui://<origin label>/ ───────────────
//
// WebKitGTK takes one handler for a scheme per web context, and keeps the
// first. The default context is the whole process's, every other plugin's in
// it too, so the second plugin to open a page there had it asked of the first
// and got nothing, and the handler of one that was unloaded was still called.
// So each module has a context of its own, on the default one's data manager:
// what a page stored is where it was. ONE handler answers for a module's
// editors, and finds the page by the host part of the address: the plugin's
// origin label (uiOriginLabel), the name Windows serves under too. Every
// editor of one plugin serves the same page and folder, so an entry is counted
// rather than owned. The GTK main loop is the only thread that touches any of
// it.
//
// The scheme is registered SECURE and CORS-ENABLED. Without the second,
// WebKit refuses fetch() and module scripts on a scheme that is not http(s),
// and a page that imports three.js fails on its first line.
namespace uidetail {

struct ServedPage {
  std::string html;
  const UiAssets* assets = nullptr;
  int editors = 0;
};

inline std::map<std::string, ServedPage>& servedPages() {
  static std::map<std::string, ServedPage> pages;
  return pages;
}

inline void answerUiRequest(GObjectPtr request, void*) {
  Api& a = api();
  std::string host, path;
  const char* uri = a.webkit_uri_scheme_request_get_uri(request);
  uiSplitSchemeUrl(uri ? uri : "", host, path);
  const auto page = servedPages().find(host);
  const unsigned char* data = nullptr;
  size_t size = 0;
  std::string mime;
  void (*release)(void*) = nullptr;
  if (page != servedPages().end()) {
    if (uiAssetPath(path) == "editor.html") {
      // A copy: the editor that owns this page may close before WebKit has
      // read the stream to its end.
      void* copy = std::malloc(page->second.html.size() + 1);
      if (copy) {
        std::memcpy(copy, page->second.html.data(), page->second.html.size());
        data = (const unsigned char*) copy;
        size = page->second.html.size();
        release = &std::free;
        mime = "text/html";
      }
    } else if (const UiAsset* asset = page->second.assets ? page->second.assets->find(path) : nullptr) {
      data = asset->data; // compiled into the plugin: lives as long as it does
      size = asset->size;
      mime = uiMimeFor(asset->path);
      mime = mime.substr(0, mime.find(';')); // the type alone; WebKit takes no parameters here
      if (a.canServeParts) {
        void* sent = a.webkit_uri_scheme_request_get_http_headers(request);
        const char* asked = sent ? a.soup_message_headers_get_one(sent, "Range") : nullptr;
        const UiRange part = uiRangeFor(asked ? asked : "", size);
        GObjectPtr stream = a.g_memory_input_stream_new_from_data(data + part.from, (long) part.length, nullptr);
        GObjectPtr response = a.webkit_uri_scheme_response_new(stream, (long long) part.length);
        a.webkit_uri_scheme_response_set_status(response, (unsigned) part.status,
                                                part.status == 200   ? "OK"
                                                : part.status == 206 ? "Partial Content"
                                                                     : "Range Not Satisfiable");
        a.webkit_uri_scheme_response_set_content_type(response, mime.c_str());
        void* headers = a.soup_message_headers_new(1); // SOUP_MESSAGE_HEADERS_RESPONSE
        a.soup_message_headers_append(headers, "Accept-Ranges", "bytes");
        if (!part.contentRange.empty())
          a.soup_message_headers_append(headers, "Content-Range", part.contentRange.c_str());
        a.webkit_uri_scheme_response_set_http_headers(response, headers); // takes them
        a.webkit_uri_scheme_request_finish_with_response(request, response);
        a.g_object_unref(response);
        a.g_object_unref(stream);
        return;
      }
    }
  }
  if (data) {
    GObjectPtr stream = a.g_memory_input_stream_new_from_data(data, (long) size, release);
    a.webkit_uri_scheme_request_finish(request, stream, (long long) size, mime.c_str());
    a.g_object_unref(stream);
    return;
  }
  // Not in the folder: a 404 where WebKit can say one, a load error where not.
  if (a.webkit_uri_scheme_response_new && a.webkit_uri_scheme_response_set_status &&
      a.webkit_uri_scheme_request_finish_with_response) {
    GObjectPtr empty = a.g_memory_input_stream_new_from_data("", 0, nullptr);
    GObjectPtr response = a.webkit_uri_scheme_response_new(empty, 0);
    a.webkit_uri_scheme_response_set_status(response, 404, "Not Found");
    a.webkit_uri_scheme_request_finish_with_response(request, response);
    a.g_object_unref(response);
    a.g_object_unref(empty);
    return;
  }
  void* error = a.g_error_new_literal(a.g_quark_from_static_string("sonore-ui"), 404,
                                      "not in the plugin's folder");
  a.webkit_uri_scheme_request_finish_error(request, error);
  a.g_error_free(error);
}

/** Keeps this module in memory until the program ends, though its host lets
 *  go of it. A program of our own is there as long anyway. */
inline void stayLoaded() {
  Dl_info self{};
  if (dladdr((void*) &answerUiRequest, &self) && self.dli_fname)
    (void) dlopen(self.dli_fname, RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE);
}

/** This module's web context, with the scheme on it: made for its first page
 *  with a folder and kept, as WebKit keeps the default one -- and the module
 *  with it. Unloaded and loaded again it made another, and the one before was
 *  nobody's, with the thread WebKit gives each to follow the display. */
inline GObjectPtr servingContext() {
  static GObjectPtr made = [] {
    Api& a = api();
    GObjectPtr context = a.webkit_web_context_new_with_website_data_manager(
        a.webkit_web_context_get_website_data_manager(a.webkit_web_context_get_default()));
    if (!context) return context;
    if (GObjectPtr security = a.webkit_web_context_get_security_manager(context)) {
      a.webkit_security_manager_register_uri_scheme_as_secure(security, kUiScheme);
      a.webkit_security_manager_register_uri_scheme_as_cors_enabled(security, kUiScheme);
    }
    a.webkit_web_context_register_uri_scheme(context, kUiScheme, &answerUiRequest, nullptr, nullptr);
    stayLoaded();
    return context;
  }();
  return made;
}

} // namespace uidetail

/**
 * A webview inside a GtkPlug, embedded in the host's X11 window.
 *
 * Same contract as the Win32 backend: create() works immediately, everything
 * else tolerates not being ready, and destroy() is safe at any point.
 */
class WebViewHost {
public:
  std::function<void(const BridgeMessage&)> onMessage;
  /**
   * Whether the PAGE wants the keyboard. False by default, because a webview
   * with focus swallows every keystroke and the spacebar is transport in
   * every DAW there is.
   *
   * While it is false, a key the page made no use of goes to the host's
   * window (onKeyUnused); while it is true, none does.
   */
  bool captureKeys = false;

  std::function<void()> onTick;

  ~WebViewHost() {
    onMessage = nullptr; // whoever it told is being destroyed too
    destroy();
  }
  WebViewHost() = default;
  WebViewHost(const WebViewHost&) = delete;
  WebViewHost& operator=(const WebViewHost&) = delete;

  /** The folder the page is served with, for a page that is not the
   *  plugin's own (see webview_win32.h). Before create(). */
  void setAssets(const UiAssets* assets) { assets_ = assets; }

  bool create(unsigned long parentXWindow, uint32_t width, uint32_t height, std::string html,
              std::string bridge, std::string userDataName) {
    if (plug_) return true;
    id_ = std::move(userDataName);
    width_ = width;
    height_ = height;
    deaths_ = 0;

    Api& a = api();
    if (!a.ok) {
      status_ = a.error;
      report();
      return false;
    }
    // Safe to ask again, and false rather than the end of the program where
    // there is no display or it is not one a host's window can be on.
    if (!start(a.library, true)) {
      status_ = "GTK has no X display here";
      report();
      return false;
    }

    host_ = parentXWindow;
    plug_ = a.gtk_plug_new(parentXWindow);
    if (!plug_) {
      status_ = "could not embed into the host window";
      report();
      return false;
    }
    return finishCreate(std::move(html), std::move(bridge));
  }

  /** The standalone variant: the webview goes into a container WE were given
   *  (a gtk_window), instead of a GtkPlug embedded in someone else's window.
   *  Everything after the parent differs not at all, so it is shared. */
  bool createInContainer(GtkWidgetPtr container, uint32_t width, uint32_t height,
                         std::string html, std::string bridge, std::string userDataName) {
    if (plug_) return true;
    id_ = std::move(userDataName);
    width_ = width;
    height_ = height;
    Api& a = api();
    if (!a.ok) {
      status_ = a.error;
      report();
      return false;
    }
    plug_ = container;
    ownsPlug_ = false; // the caller's window is the caller's to destroy
    return finishCreate(std::move(html), std::move(bridge));
  }

private:
  bool finishCreate(std::string html, std::string bridge) {
    Api& a = api();

    if (!assets_) assets_ = registeredUiAssets();
    GObjectPtr serving = assets_ && a.canServe ? uidetail::servingContext() : nullptr;
    webview_ = serving ? a.webkit_web_view_new_with_context(serving) : a.webkit_web_view_new();
    if (!webview_) {
      status_ = "WebKit refused to create a view";
      a.gtk_container_add(plug_, a.gtk_label_new(status_.c_str()));
      a.gtk_widget_show_all(plug_);
      report();
      return false;
    }

    // A plugin face is an appliance: no dev tools. WebGL said in so many
    // words: it has been on by default for years, but a page drawing in 3D
    // should not depend on a distribution's choice of default.
    if (a.webkit_web_view_get_settings && a.webkit_settings_set_enable_developer_extras) {
      if (GObjectPtr settings = a.webkit_web_view_get_settings(webview_)) {
        a.webkit_settings_set_enable_developer_extras(settings, 0);
        if (a.webkit_settings_set_enable_webgl) a.webkit_settings_set_enable_webgl(settings, 1);
        // A page is UTF-8, as the other backends say in its Content-Type. A
        // scheme's answer has no room for that here, and one that does not
        // say so itself was read as Latin-1.
        if (a.webkit_settings_set_default_charset) a.webkit_settings_set_default_charset(settings, "utf-8");
      }
    }

    // The bridge, injected before page script, plus the message channel the
    // bridge posts to (window.webkit.messageHandlers.sonore).
    if (GObjectPtr manager = a.webkit_web_view_get_user_content_manager(webview_)) {
      if (GObjectPtr script = a.webkit_user_script_new(pathio::wellFormedUtf8(bridge).c_str(), kInjectTopFrameOnly,
                                                       kInjectAtDocumentStart, nullptr, nullptr)) {
        a.webkit_user_content_manager_add_script(manager, script);
        a.webkit_user_script_unref(script); // the manager has its own
      }
      a.webkit_user_content_manager_register_script_message_handler(manager, "sonore");
      // Held, because it can outlive the view and must not go on calling this.
      manager_ = a.g_object_ref(manager);
      messages_ = a.g_signal_connect_data(manager, "script-message-received::sonore",
                                          (void (*)()) &WebViewHost::onScriptMessage, this,
                                          nullptr, 0);
    }
    // A widget goes when the window it is in goes, and whose window that is is
    // not for us to say. Whoever is first, the other has to hear of it.
    viewGone_ = a.g_signal_connect_data(webview_, "destroy", (void (*)()) &WebViewHost::onGone,
                                        this, nullptr, 0);
    if (ownsPlug_)
      plugGone_ = a.g_signal_connect_data(plug_, "destroy", (void (*)()) &WebViewHost::onGone,
                                          this, nullptr, 0);

    // The page stays the page (webviewMayNavigate): asked before every
    // navigation, in the page and in its frames, and before every new window.
    a.g_signal_connect_data(webview_, "decide-policy", (void (*)()) &WebViewHost::onDecidePolicy,
                            this, nullptr, 0);

    // Keys the page did not use. WebKit asks the page, and then lets the same
    // event through the view again, unhandled: AFTER the view's own handler
    // is where only those arrive. On the view and not on the plug, whose
    // bindings would take the spacebar and the arrows first.
    if (ownsPlug_ && a.XSendEvent && a.XDefaultRootWindow && a.gdk_event_get_keycode &&
        a.gdk_event_get_state && a.gdk_event_get_time && a.gdk_x11_get_default_xdisplay) {
      constexpr int kAfter = 1; // G_CONNECT_AFTER
      a.g_signal_connect_data(webview_, "key-press-event", (void (*)()) &WebViewHost::onKeyUnused,
                              this, nullptr, kAfter);
      a.g_signal_connect_data(webview_, "key-release-event", (void (*)()) &WebViewHost::onKeyUp,
                              this, nullptr, 0);
    }

    // The paths of files dragged over the page, which gets the files without
    // them (sonore.loadDropped). Before WebKit's own handler of the signal.
    if (a.gtk_selection_data_get_uris && a.g_filename_from_uri && a.g_strfreev)
      a.g_signal_connect_data(webview_, "drag-data-received", (void (*)()) &WebViewHost::onDragData,
                              this, nullptr, 0);

    a.gtk_container_add(plug_, webview_);
    askForSize();
    applyZoom();
    html_ = std::move(html);
    a.g_signal_connect_data(webview_, "web-process-terminated",
                            (void (*)()) &WebViewHost::onPageDied, this, nullptr, 0);
    // A page with a folder is served, under the plugin's own origin, so its
    // modules and files load by relative URL; one without is loaded as the
    // string it is, as it always was.
    if (serving) {
      servedHost_ = uiOriginLabel(id_);
      uidetail::ServedPage& page = uidetail::servedPages()[servedHost_];
      page.html = html_;
      page.assets = assets_;
      ++page.editors;
      pageUri_ = std::string(kUiScheme) + "://" + servedHost_ + "/editor.html";
    } else {
      if (assets_) {
        status_ = "this WebKitGTK cannot serve the page's folder; showing the page alone";
        report();
      }
    }
    loadPage();
    a.gtk_widget_show_all(plug_);
    showWindow();

    ready_ = true;
    timer_ = a.g_timeout_add(33, &WebViewHost::onTimer, this);
    return true;
  }

public:
  void destroy() {
    holds_.letGo(onMessage);
    holds_.setShown(true, nullptr); // the next one is, until it is hidden
    letGo();
    captureKeys = false; // the page that asked is gone (see webview_win32.h)
    if (!plug_ && !webview_) return;
    Api& a = api();
    if (webview_ && viewGone_) a.g_signal_handler_disconnect(webview_, viewGone_);
    if (plug_ && plugGone_) a.g_signal_handler_disconnect(plug_, plugGone_);
    viewGone_ = plugGone_ = 0;
    // Destroying the plug destroys the webview it contains. A borrowed
    // container (the standalone's own window) is not ours to destroy;
    // only the webview inside it is.
    if (ownsPlug_ && plug_) a.gtk_widget_destroy(plug_);
    else if (webview_) a.gtk_widget_destroy(webview_);
    plug_ = nullptr;
    webview_ = nullptr;
    flush();
    // What is left of it is cleared up by the loop, and with nobody else running
    // one this is the last chance.
    if (ownsPlug_ && !pumping_ && !driven()) iterate(a, 20.0);
  }

  /**
   * [main-thread] Run GTK for a moment, for a host that does not.
   *
   * A page is loaded, drawn and answered by GLib's main loop, which a GTK
   * program runs and any other does not know of. In one of those the editor
   * was a blank window that never did anything. The wrapper calls this from a
   * timer the host gave it.
   *
   * Does nothing while somebody is running the loop: they do it better.
   */
  void pump() {
    if (!webview_ || pumping_ || driven()) return;
    pumping_ = true;
    const std::weak_ptr<int> alive = alive_;
    iterate(api(), 8.0);
    if (!alive.expired()) pumping_ = false; // a page may have closed the plugin
  }

  bool ready() const { return ready_; }
  /** The platform window this view lives in, as an opaque handle: an HWND on
   *  Windows, a GtkWidget* under GTK, an NSView* on macOS. Only a modal
   *  dialog needs it, and only so the dialog is owned by the editor rather
   *  than floating loose behind the DAW. */
  void* nativeWindow() const { return (void*) webview_; }
  const std::string& status() const { return status_; }
  void* handle() const { return plug_; }

  /**
   * How many device pixels the host says one of the page's is worth.
   *
   * The host makes the window that much bigger. A page not told so is laid out
   * in all of it, with every control the size it is on an ordinary screen. May
   * be called before create().
   */
  void setScale(double scale) {
    if (!(scale > 0.0)) return;
    scale_ = scale;
    if (webview_) applyZoom();
  }

  void setSize(uint32_t width, uint32_t height) {
    width_ = width;
    height_ = height;
    if (!webview_) return;
    askForSize();
    fitWindow();
  }

  /** The X window of the plug, once it has one. 0 in a window of our own. */
  unsigned long plugWindow() const {
    Api& a = api();
    if (!ownsPlug_ || !plug_ || !a.gdk_x11_window_get_xid || !a.gdk_x11_get_default_xdisplay)
      return 0;
    void* const window = a.gtk_widget_get_window(plug_);
    return window ? a.gdk_x11_window_get_xid(window) : 0;
  }

  void setVisible(bool visible) {
    holds_.setShown(visible, onMessage);
    Api& a = api();
    if (!plug_) return;
    if (visible) {
      a.gtk_widget_show_all(plug_);
      showWindow();
    } else {
      a.gtk_widget_hide(plug_);
      flush();
    }
  }

  void eval(const std::string& js) {
    Api& a = api();
    if (js.empty() || !ready_ || !webview_ || !a.webkit_web_view_run_javascript) return;
    // Well-formed, or WebKit runs none of it and says nothing: one preset
    // whose file is named in another encoding took the list, and the values
    // sent with it, from the page.
    a.webkit_web_view_run_javascript(webview_, pathio::wellFormedUtf8(js).c_str(), nullptr, nullptr, nullptr);
  }

private:
  // A GtkPlug leaves two things to the window it is in: to show it, and to size
  // it. That is XEmbed, which both formats ask of a host and few hosts do. In
  // the others the page ran, answered, and was never on the screen. An embedder
  // that does its part finds it done.

  void showWindow() {
    Api& a = api();
    fitWindow();
    const unsigned long window = plugWindow();
    if (window && a.XMapWindow) a.XMapWindow(a.gdk_x11_get_default_xdisplay(), window);
    flush();
  }
  /** In device pixels, as the host speaks. */
  void fitWindow() {
    Api& a = api();
    const unsigned long window = plugWindow();
    if (window && a.XResizeWindow && width_ > 0 && height_ > 0)
      a.XResizeWindow(a.gdk_x11_get_default_xdisplay(), window, width_, height_);
    flush();
  }
  /** GTK counts in units of its own scale, which on a dense screen is more than
   *  a pixel, and has drawn the page that much bigger already. */
  int gtkUnit() const {
    const int scale = api().gtk_widget_get_scale_factor(webview_);
    return scale > 1 ? scale : 1;
  }
  void applyZoom() {
    if (ownsPlug_) api().webkit_web_view_set_zoom_level(webview_, scale_ / gtkUnit());
  }
  /** What an embedder that does its part will ask the plug. */
  void askForSize() {
    Api& a = api();
    const int unit = gtkUnit();
    a.gtk_widget_set_size_request(webview_, (int) width_ / unit, (int) height_ / unit);
  }
  /** A request is in our own buffer until it is sent, and it is the loop that
   *  sends it. The host may look before that comes round. */
  void flush() {
    Api& a = api();
    if (ownsPlug_ && a.XFlush && a.gdk_x11_get_default_xdisplay)
      a.XFlush(a.gdk_x11_get_default_xdisplay());
  }

  static double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
  }

  /** Has the loop been round lately without our help? */
  bool driven() const { return drivenAtMs_ > 0.0 && nowMs() - drivenAtMs_ < 100.0; }

  /** Everything that is waiting, or as much of it as fits in `ms`. */
  static void iterate(Api& a, double ms) {
    const double until = nowMs() + ms;
    while (a.g_main_context_iteration(nullptr, 0) && nowMs() < until) {}
  }

  /** Everything that would call this object back. */
  void letGo() {
    Api& a = api();
    if (timer_) a.g_source_remove(timer_);
    timer_ = 0;
    if (manager_) {
      if (messages_) a.g_signal_handler_disconnect(manager_, messages_);
      a.g_object_unref(manager_);
    }
    manager_ = nullptr;
    messages_ = 0;
    ready_ = false;
    if (!servedHost_.empty()) {
      auto& pages = uidetail::servedPages();
      const auto page = pages.find(servedHost_);
      if (page != pages.end() && --page->second.editors <= 0) pages.erase(page);
      servedHost_.clear();
      pageUri_.clear();
    }
  }

  void loadPage() {
    Api& a = api();
    if (!pageUri_.empty()) a.webkit_web_view_load_uri(webview_, pageUri_.c_str());
    else a.webkit_web_view_load_html(webview_, html_.c_str(), nullptr);
  }

  /**
   * The process that drew the page is gone: killed, out of memory, or crashed.
   * What it leaves is a blank window, for good.
   *
   * So the page is loaded again, and says so as it did the first time. A page
   * that is what kills it must not do so for ever.
   */
  static void onPageDied(GtkWidgetPtr widget, int /*reason*/, void* self) {
    auto* host = static_cast<WebViewHost*>(self);
    if (widget != host->webview_) return; // on its way out
    host->holds_.letGo(host->onMessage);
    if (widget != host->webview_) return;
    // In a row, that is. Three in a month is a computer.
    const double t = nowMs();
    if (t - host->diedAtMs_ > 60000.0) host->deaths_ = 0;
    host->diedAtMs_ = t;
    if (++host->deaths_ <= 3) return host->loadPage();
    api().webkit_web_view_load_html(
        widget,
        "<!doctype html><body style='background:#16181c;color:#c8ccd2;font:14px sans-serif;"
        "padding:24px'>This interface keeps stopping. Close the window and open it again.",
        nullptr);
  }

  /** GTK is destroying one of the two, and not because destroy() asked. */
  static void onGone(GtkWidgetPtr widget, void* self) {
    auto* host = static_cast<WebViewHost*>(self);
    host->letGo();
    if (widget == host->webview_) {
      host->webview_ = nullptr;
      host->viewGone_ = 0;
      if (!host->ownsPlug_) host->plug_ = nullptr; // borrowed, and going too
    }
    if (widget == host->plug_) {
      host->plug_ = nullptr;
      host->plugGone_ = 0;
    }
  }

  static int onTimer(void* self) {
    auto* host = static_cast<WebViewHost*>(self);
    if (!host->pumping_) host->drivenAtMs_ = nowMs();
    if (host->onTick) host->onTick();
    return 1; // G_SOURCE_CONTINUE
  }

  /** "decide-policy". TRUE says the decision is made here; FALSE leaves it to
   *  WebKit, whose default for a navigation is to go ahead -- which is what an
   *  allowed one wants, and what a response (type 2) should always get. A new
   *  window is refused whatever its address. */
  static int onDecidePolicy(GtkWidgetPtr /*view*/, GObjectPtr decision, int type, void* self) {
    if (type != kPolicyNavigationAction && type != kPolicyNewWindowAction) return 0;
    Api& a = api();
    if (type == kPolicyNavigationAction) {
      GObjectPtr action = a.webkit_navigation_policy_decision_get_navigation_action(decision);
      GObjectPtr request = action ? a.webkit_navigation_action_get_request(action) : nullptr;
      const char* uri = request ? a.webkit_uri_request_get_uri(request) : nullptr;
      // The served page itself (and its reload) is the one address besides
      // webviewMayNavigate's that the page may be at; another file of the
      // folder is not a page to go to.
      const auto* host = static_cast<const WebViewHost*>(self);
      if (uri && (webviewMayNavigate(uri) || (host && !host->pageUri_.empty() && host->pageUri_ == uri)))
        return 0;
    }
    a.webkit_policy_decision_ignore(decision);
    return 1;
  }

  /** An XKeyEvent, declared rather than included like the rest of X here. The
   *  union pads it to the size of an XEvent, which is what is sent. */
  union KeyEventX {
    struct {
      int type;
      unsigned long serial;
      int sendEvent;
      void* display;
      unsigned long window, root, subwindow, time;
      int x, y, xRoot, yRoot;
      unsigned state, keycode;
      int sameScreen;
    } key;
    long pad[24];
  };

  /** To the host's window, or to the nearest one above it that listens for
   *  keys: what the server does with a key nobody below asked for. */
  void sendKey(bool down, unsigned keycode, unsigned state, unsigned long time) {
    Api& a = api();
    void* display = a.gdk_x11_get_default_xdisplay();
    if (!display || !host_) return;
    KeyEventX e{};
    e.key.type = down ? 2 : 3; // KeyPress, KeyRelease
    e.key.display = display;
    e.key.window = host_;
    e.key.root = a.XDefaultRootWindow(display);
    e.key.time = time;
    e.key.state = state & 0x1fff; // GDK's own bits are above X's thirteen
    e.key.keycode = keycode;
    e.key.sameScreen = 1;
    // The host's window can have gone since: not a reason to end the host.
    const bool trapped = a.gdk_error_trap_push && a.gdk_error_trap_pop_ignored;
    if (trapped) a.gdk_error_trap_push();
    a.XSendEvent(display, host_, 1, down ? 1L : 2L, &e); // KeyPressMask, KeyReleaseMask
    if (a.XFlush) a.XFlush(display);
    if (trapped) a.gdk_error_trap_pop_ignored();
  }

  /** What a drag over the page carries, in one of its types. WebKit asks for
   *  them as the drag comes in, so the paths are here before the drop is; each
   *  can be asked for once. */
  static void onDragData(GtkWidgetPtr, void* /*context*/, int, int, void* data, unsigned, unsigned, void* self) {
    Api& a = api();
    char** uris = a.gtk_selection_data_get_uris(data);
    if (!uris) return; // another of its types
    std::vector<std::string> files;
    for (char** u = uris; *u; ++u) {
      char* path = a.g_filename_from_uri(*u, nullptr, nullptr);
      files.push_back(path ? path : "");
      if (path) a.g_free(path);
    }
    a.g_strfreev(uris);
    // How many, before the page hears of the drop: 2.52 does not show it the
    // files. None for links, which are a list of addresses too.
    size_t there = 0;
    for (const std::string& f : files) there += !f.empty();
    auto* host = static_cast<WebViewHost*>(self);
    host->dropped_ = std::move(files);
    host->eval("window.sonore&&sonore.__dropped&&sonore.__dropped(" +
               std::to_string(there ? host->dropped_.size() : 0) + ");");
  }

  /** Ctrl+Z in a text field, and with Shift the other way: WebKitGTK has the
   *  commands and leaves the keys to the program around it. */
  int undoTyping(void* event) {
    Api& a = api();
    unsigned key = 0, state = 0;
    if (!a.gdk_event_get_keyval || !a.webkit_web_view_execute_editing_command ||
        !a.gdk_event_get_keyval(event, &key) || (key != 'z' && key != 'Z'))
      return 0;
    a.gdk_event_get_state(event, &state);
    constexpr unsigned kShift = 1u, kControl = 4u, kAlt = 8u;
    if ((state & (kControl | kAlt)) != kControl) return 0;
    a.webkit_web_view_execute_editing_command(webview_, (state & kShift) ? "Redo" : "Undo");
    return 1;
  }

  /** A key the page had and did not use. */
  static int onKeyUnused(GtkWidgetPtr, void* event, void* self) {
    auto* host = static_cast<WebViewHost*>(self);
    Api& a = api();
    if (host->captureKeys) return host->undoTyping(event);
    // A host that embeds by the protocol (GtkSocket) saw the key before it
    // gave it to us, and would only give it to us again. The focus it gives by
    // that protocol is what tells it from the rest; gtk_plug_get_embedded()
    // says yes to any window at all.
    if (a.gtk_window_has_toplevel_focus && a.gtk_window_has_toplevel_focus(host->plug_)) return 0;
    unsigned short code = 0;
    unsigned state = 0;
    if (!a.gdk_event_get_keycode(event, &code) || !code || code > 255) return 0;
    a.gdk_event_get_state(event, &state);
    const unsigned time = a.gdk_event_get_time(event);
    // The same press back from a host that passes keys down by its own means.
    if (code == host->sentCode_ && time == host->sentTime_ && time != 0) return 1;
    host->sentCode_ = code;
    host->sentTime_ = time;
    host->keysDown_[code] = true;
    host->sendKey(true, code, state, time);
    return 1;
  }

  /** The host hears of the release of exactly what it heard pressed, whatever
   *  the page makes of it: a key it thinks is held is worse than none. */
  static int onKeyUp(GtkWidgetPtr, void* event, void* self) {
    auto* host = static_cast<WebViewHost*>(self);
    Api& a = api();
    unsigned short code = 0;
    unsigned state = 0;
    if (!a.gdk_event_get_keycode(event, &code) || code > 255 || !host->keysDown_[code]) return 0;
    host->keysDown_[code] = false;
    a.gdk_event_get_state(event, &state);
    host->sendKey(false, code, state, a.gdk_event_get_time(event));
    return 0;
  }

  static void onScriptMessage(GObjectPtr /*manager*/, void* result, void* self) {
    auto* host = static_cast<WebViewHost*>(self);
    Api& a = api();
    if (!host->onMessage || !a.webkit_javascript_result_get_js_value || !a.jsc_value_to_string)
      return;
    GObjectPtr value = a.webkit_javascript_result_get_js_value(result);
    if (!value) return;
    char* text = a.jsc_value_to_string(value);
    if (!text) return;
    BridgeMessage msg = parseBridgeMessage(std::string(text));
    if (a.g_free) a.g_free(text);
    if (msg.kind == BridgeMessage::Kind::Dropped) {
      std::string path;
      auto& files = host->dropped_;
      if (msg.index >= 0 && (size_t) msg.index < files.size()) path.swap(files[(size_t) msg.index]);
      if (!takeDropped(msg, std::move(path))) return;
    }
    host->holds_.deliver(host->onMessage, msg);
  }

  void report() const {
    std::fprintf(stderr, "[sonore:webview] %s\n", status_.c_str());
  }

  GtkWidgetPtr plug_ = nullptr;
  GtkWidgetPtr webview_ = nullptr;
  GObjectPtr manager_ = nullptr;
  std::vector<std::string> dropped_; // the last drag's paths, as the page numbers them
  unsigned long host_ = 0;     // the window the host gave us
  bool keysDown_[256] = {};    // the keys the host has been told are down
  unsigned sentCode_ = 0, sentTime_ = 0; // the last press it was told of
  bool ownsPlug_ = true;
  unsigned long messages_ = 0, viewGone_ = 0, plugGone_ = 0;
  unsigned timer_ = 0;
  double drivenAtMs_ = 0.0, diedAtMs_ = 0.0;
  double scale_ = 1.0;
  int deaths_ = 0;
  /** What the page holds, let go of when it goes. */
  bridgedetail::PageHolds holds_;
  std::string html_;
  bool pumping_ = false;
  std::shared_ptr<int> alive_ = std::make_shared<int>(0);
  /** The plugin's id, the folder, and where its page is served (empty when
   *  it is loaded as a string). */
  std::string id_, servedHost_, pageUri_;
  const UiAssets* assets_ = nullptr;
  uint32_t width_ = 700, height_ = 420;
  bool ready_ = false;
  std::string status_;
};

} // namespace gtk
} // namespace sonore

#endif // __linux__
