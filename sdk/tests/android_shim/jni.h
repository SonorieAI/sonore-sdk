// SPDX-License-Identifier: Apache-2.0
// The JNI that android_jni.h and midi_input.h call, standing in for Android's,
// so that android_midi_test runs their Android half where there is no Android.
// Java here has every class and method, and keeps the natives it is given.
#pragma once

#include <cstdint>
#include <vector>

struct FakeObject {};
typedef FakeObject* jobject;
typedef FakeObject* jclass;
typedef FakeObject* jstring; // a const char* underneath
typedef FakeObject* jmethodID;
typedef int32_t jint;
#define JNI_OK 0
#define JNI_VERSION_1_6 0x00010006

struct JNINativeMethod {
  const char* name;
  const char* signature;
  void* fnPtr;
};

struct JNIEnv {
  std::vector<JNINativeMethod> natives;

  static FakeObject* some() {
    static FakeObject object;
    return &object;
  }
  bool ExceptionCheck() { return false; }
  void ExceptionClear() {}
  jclass GetObjectClass(jobject) { return some(); }
  jmethodID GetMethodID(jclass, const char*, const char*) { return some(); }
  jmethodID GetStaticMethodID(jclass, const char*, const char*) { return some(); }
  template <class... Args>
  jobject CallObjectMethod(jobject, jmethodID, Args...) { return some(); }
  template <class... Args>
  void CallStaticVoidMethod(jclass, jmethodID, Args...) {}
  jstring NewStringUTF(const char* text) { return (jstring) (void*) const_cast<char*>(text); }
  const char* GetStringUTFChars(jstring s, void*) { return (const char*) (void*) s; }
  void ReleaseStringUTFChars(jstring, const char*) {}
  jobject NewGlobalRef(jobject o) { return o; }
  void DeleteLocalRef(jobject) {}
  jint RegisterNatives(jclass, const JNINativeMethod* methods, jint count) {
    natives.assign(methods, methods + count);
    return JNI_OK;
  }
};

struct JavaVM {
  JNIEnv* env = nullptr;
  jint GetEnv(void** out, jint) {
    *out = env;
    return JNI_OK;
  }
  jint AttachCurrentThread(JNIEnv** out, void*) {
    *out = env;
    return JNI_OK;
  }
};
