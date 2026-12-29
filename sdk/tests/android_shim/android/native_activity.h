// SPDX-License-Identifier: Apache-2.0
// The part of an activity that android_jni.h and android_app.h read. See
// ../jni.h.
#pragma once

#include <jni.h>

struct ANativeActivity;
struct ANativeWindow;
struct AInputQueue;
struct AAssetManager;
struct ARect { int32_t left, top, right, bottom; };

struct ANativeActivityCallbacks {
  void (*onStart)(ANativeActivity*) = nullptr;
  void (*onResume)(ANativeActivity*) = nullptr;
  void (*onPause)(ANativeActivity*) = nullptr;
  void (*onStop)(ANativeActivity*) = nullptr;
  void (*onDestroy)(ANativeActivity*) = nullptr;
  void (*onNativeWindowCreated)(ANativeActivity*, ANativeWindow*) = nullptr;
  void (*onNativeWindowResized)(ANativeActivity*, ANativeWindow*) = nullptr;
  void (*onNativeWindowRedrawNeeded)(ANativeActivity*, ANativeWindow*) = nullptr;
  void (*onNativeWindowDestroyed)(ANativeActivity*, ANativeWindow*) = nullptr;
  void (*onInputQueueCreated)(ANativeActivity*, AInputQueue*) = nullptr;
  void (*onInputQueueDestroyed)(ANativeActivity*, AInputQueue*) = nullptr;
  void (*onContentRectChanged)(ANativeActivity*, const ARect*) = nullptr;
  void (*onConfigurationChanged)(ANativeActivity*) = nullptr;
};

struct ANativeActivity {
  JavaVM* vm = nullptr;
  JNIEnv* env = nullptr;
  jobject clazz = nullptr;
  ANativeActivityCallbacks* callbacks = nullptr;
  const char* internalDataPath = nullptr;
  AAssetManager* assetManager = nullptr;
};

inline void ANativeActivity_setWindowFlags(ANativeActivity*, uint32_t, uint32_t) {}
