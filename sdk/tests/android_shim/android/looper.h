// SPDX-License-Identifier: Apache-2.0
// See ../jni.h. A looper is a list of what it was asked to watch; the test
// calls it.
#pragma once
#include <map>
typedef int (*ALooper_callbackFunc)(int fd, int events, void* data);
enum { ALOOPER_EVENT_INPUT = 1 };
struct ALooper {
  struct Watched {
    int ident;
    ALooper_callbackFunc callback;
    void* data;
  };
  std::map<int, Watched> fds;
};
inline ALooper* ALooper_forThread() {
  static ALooper looper;
  return &looper;
}
inline int ALooper_addFd(ALooper* looper, int fd, int ident, int, ALooper_callbackFunc callback, void* data) {
  looper->fds[fd] = {ident, callback, data};
  return 1;
}
inline int ALooper_removeFd(ALooper* looper, int fd) { return (int) looper->fds.erase(fd); }
