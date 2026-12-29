// SPDX-License-Identifier: Apache-2.0
// The part of an activity that android_jni.h reads. See ../jni.h.
#pragma once

#include <jni.h>

struct ANativeActivity {
  JavaVM* vm = nullptr;
  JNIEnv* env = nullptr;
  jobject clazz = nullptr;
};
