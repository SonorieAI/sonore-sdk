// SPDX-License-Identifier: Apache-2.0
// See ../jni.h. A window is its pixels.
#pragma once
#include <cstdint>
#include <vector>
#include <android/native_activity.h>
enum { WINDOW_FORMAT_RGBA_8888 = 1, WINDOW_FORMAT_RGBX_8888 = 2 };
struct ANativeWindow {
  int32_t width = 0, height = 0;
  std::vector<uint32_t> pixels = std::vector<uint32_t>();
};
struct ANativeWindow_Buffer {
  int32_t width, height, stride, format;
  void* bits;
};
inline void ANativeWindow_acquire(ANativeWindow*) {}
inline void ANativeWindow_release(ANativeWindow*) {}
inline int32_t ANativeWindow_getWidth(ANativeWindow* w) { return w->width; }
inline int32_t ANativeWindow_getHeight(ANativeWindow* w) { return w->height; }
inline int32_t ANativeWindow_setBuffersGeometry(ANativeWindow*, int32_t, int32_t, int32_t) { return 0; }
inline int32_t ANativeWindow_lock(ANativeWindow* w, ANativeWindow_Buffer* out, ARect*) {
  w->pixels.resize((size_t) w->width * (size_t) w->height);
  *out = {w->width, w->height, w->width, WINDOW_FORMAT_RGBA_8888, w->pixels.data()};
  return 0;
}
inline int32_t ANativeWindow_unlockAndPost(ANativeWindow*) { return 0; }
