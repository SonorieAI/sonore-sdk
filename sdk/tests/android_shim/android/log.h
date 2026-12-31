// SPDX-License-Identifier: Apache-2.0
// See ../jni.h. The device log is the test's output.
#pragma once
#include <cstdarg>
#include <cstdio>
enum { ANDROID_LOG_INFO = 4 };
inline int __android_log_vprint(int, const char*, const char* format, va_list args) {
  std::printf("  log: ");
  std::vprintf(format, args);
  return std::puts("");
}
inline int __android_log_print(int priority, const char* tag, const char* format, ...) {
  va_list args;
  va_start(args, format);
  __android_log_vprint(priority, tag, format, args);
  va_end(args);
  return 0;
}
