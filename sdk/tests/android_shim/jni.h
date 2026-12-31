// SPDX-License-Identifier: Apache-2.0
// The JNI the SDK's Android headers call, standing in for Android's, so that
// android_midi_test and android_app_test run them where there is no Android.
// Java here has every class and method, and keeps the natives it is given. What
// a method answers is `answer`'s to say, by the method's name: a number, or for
// an object its address. Unasked, every number is 0 and every object some().
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <type_traits>
#include <vector>

struct FakeObject {
  std::string name; // of a class, a method or a field
};
typedef FakeObject* jobject;
typedef FakeObject* jclass;
typedef FakeObject* jstring; // a const char* underneath
typedef FakeObject* jbyteArray;
typedef FakeObject* jobjectArray;
typedef FakeObject* jmethodID;
typedef FakeObject* jfieldID;
typedef int32_t jint;
typedef int32_t jsize;
typedef int64_t jlong;
typedef int8_t jbyte;
typedef uint8_t jboolean;
#define JNI_OK 0
#define JNI_VERSION_1_6 0x00010006

struct JNINativeMethod {
  const char* name;
  const char* signature;
  void* fnPtr;
};

struct JNIEnv {
  using Arguments = std::vector<int64_t>;
  std::vector<JNINativeMethod> natives;
  std::function<bool(const std::string& method, const Arguments&, int64_t* result)> answer;

  static FakeObject* some() {
    static FakeObject object;
    return &object;
  }
  static FakeObject* named(const char* name) {
    static std::map<std::string, FakeObject> all;
    FakeObject& o = all[name];
    o.name = name;
    return &o;
  }
  template <class T>
  static int64_t number(T v) {
    if constexpr (std::is_pointer_v<T>) return (int64_t) (intptr_t) v;
    else return (int64_t) v;
  }
  template <class... Args>
  int64_t ask(FakeObject* method, int64_t otherwise, Args... args) {
    int64_t result = otherwise;
    if (answer && method && !answer(method->name, Arguments{number(args)...}, &result)) result = otherwise;
    return result;
  }
  static int64_t object() { return number(some()); }

  bool ExceptionCheck() { return false; }
  void ExceptionClear() {}
  jclass FindClass(const char* name) { return named(name); }
  jclass GetObjectClass(jobject) { return some(); }
  jmethodID GetMethodID(jclass, const char* name, const char*) { return named(name); }
  jmethodID GetStaticMethodID(jclass, const char* name, const char*) { return named(name); }
  jfieldID GetFieldID(jclass, const char* name, const char*) { return named(name); }
  jint GetIntField(jobject, jfieldID f) { return (jint) ask(f, 0); }
  template <class... Args>
  jobject CallObjectMethod(jobject, jmethodID m, Args... args) {
    return (jobject) (intptr_t) ask(m, object(), args...);
  }
  template <class... Args>
  jobject CallStaticObjectMethod(jclass, jmethodID m, Args... args) {
    return (jobject) (intptr_t) ask(m, object(), args...);
  }
  template <class... Args>
  jint CallIntMethod(jobject, jmethodID m, Args... args) { return (jint) ask(m, 0, args...); }
  template <class... Args>
  jint CallStaticIntMethod(jclass, jmethodID m, Args... args) { return (jint) ask(m, 0, args...); }
  template <class... Args>
  void CallVoidMethod(jobject, jmethodID m, Args... args) { ask(m, 0, args...); }
  template <class... Args>
  void CallStaticVoidMethod(jclass, jmethodID m, Args... args) { ask(m, 0, args...); }
  jstring NewStringUTF(const char* text) { return (jstring) (void*) const_cast<char*>(text); }
  const char* GetStringUTFChars(jstring s, void*) { return s == some() ? "" : (const char*) (void*) s; }
  void ReleaseStringUTFChars(jstring, const char*) {}
  jobjectArray NewObjectArray(jsize, jclass, jobject) { return some(); }
  jobject GetObjectArrayElement(jobjectArray, jsize) { return some(); }
  jsize GetArrayLength(jobject) { return 0; }
  jbyteArray NewByteArray(jsize) { return some(); }
  void SetByteArrayRegion(jbyteArray, jsize, jsize, const jbyte*) {}
  jobject NewGlobalRef(jobject o) { return o; }
  void DeleteGlobalRef(jobject) {}
  void DeleteLocalRef(jobject) {}
  jint RegisterNatives(jclass, const JNINativeMethod* methods, jint count) {
    natives.insert(natives.end(), methods, methods + count);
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
