// SPDX-License-Identifier: Apache-2.0
// See ../jni.h. An event is what the test puts in it, and the input queue is a
// queue of those, watched by the looper as a file descriptor of its own.
#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <android/looper.h>
#include <android/native_activity.h>
enum {
  AINPUT_EVENT_TYPE_KEY = 1, AINPUT_EVENT_TYPE_MOTION = 2, AKEY_EVENT_ACTION_DOWN = 0,
  AMETA_SHIFT_ON = 0x01, AMETA_ALT_ON = 0x02, AMETA_ALT_LEFT_ON = 0x10, AMETA_ALT_RIGHT_ON = 0x20,
  AMETA_CTRL_ON = 0x1000, AMETA_CTRL_LEFT_ON = 0x2000, AMETA_CTRL_RIGHT_ON = 0x4000,
  AMETA_META_ON = 0x10000, AMETA_META_LEFT_ON = 0x20000, AMETA_META_RIGHT_ON = 0x40000,
  AMETA_NUM_LOCK_ON = 0x200000,
  AMOTION_EVENT_ACTION_MASK = 0xff, AMOTION_EVENT_ACTION_POINTER_INDEX_MASK = 0xff00,
  AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT = 8,
  AMOTION_EVENT_ACTION_DOWN = 0, AMOTION_EVENT_ACTION_UP, AMOTION_EVENT_ACTION_MOVE, AMOTION_EVENT_ACTION_CANCEL,
  AMOTION_EVENT_ACTION_POINTER_DOWN = 5, AMOTION_EVENT_ACTION_POINTER_UP, AMOTION_EVENT_ACTION_HOVER_MOVE,
  AMOTION_EVENT_ACTION_SCROLL, AMOTION_EVENT_ACTION_HOVER_EXIT = 10,
  AMOTION_EVENT_AXIS_VSCROLL = 9, AMOTION_EVENT_AXIS_HSCROLL = 10,
  AMOTION_EVENT_BUTTON_SECONDARY = 2, AMOTION_EVENT_BUTTON_STYLUS_PRIMARY = 32,
  AMOTION_EVENT_TOOL_TYPE_STYLUS = 2, AMOTION_EVENT_TOOL_TYPE_MOUSE = 3, AMOTION_EVENT_TOOL_TYPE_ERASER = 4
};
struct AInputEvent {
  int32_t type = AINPUT_EVENT_TYPE_KEY, action = 0, code = 0, meta = 0;
  float x = 0.0f, y = 0.0f;
};
struct AInputQueue {
  int fd = -1; // no real one: the looper's name for it
  std::deque<AInputEvent> events;
  int handled = 0, unhandled = 0;
};
inline int32_t AInputEvent_getType(const AInputEvent* e) { return e->type; }
inline int32_t AInputEvent_getDeviceId(const AInputEvent*) { return 3; }
inline int32_t AKeyEvent_getAction(const AInputEvent* e) { return e->action; }
inline int32_t AKeyEvent_getKeyCode(const AInputEvent* e) { return e->code; }
inline int32_t AKeyEvent_getMetaState(const AInputEvent* e) { return e->meta; }
inline int32_t AMotionEvent_getAction(const AInputEvent* e) { return e->action; }
inline int32_t AMotionEvent_getMetaState(const AInputEvent* e) { return e->meta; }
inline int64_t AMotionEvent_getEventTime(const AInputEvent*) { return 0; }
inline int32_t AMotionEvent_getPointerId(const AInputEvent*, size_t) { return 0; }
inline int32_t AMotionEvent_getToolType(const AInputEvent*, size_t) { return 0; }
inline int32_t AMotionEvent_getButtonState(const AInputEvent*) { return 0; }
inline size_t AMotionEvent_getPointerCount(const AInputEvent*) { return 1; }
inline float AMotionEvent_getX(const AInputEvent* e, size_t) { return e->x; }
inline float AMotionEvent_getY(const AInputEvent* e, size_t) { return e->y; }
inline float AMotionEvent_getPressure(const AInputEvent*, size_t) { return 0.0f; }
inline float AMotionEvent_getAxisValue(const AInputEvent*, int32_t, size_t) { return 0.0f; }
inline int32_t AInputQueue_getEvent(AInputQueue* q, AInputEvent** out) {
  if (q->events.empty()) return -1;
  *out = &q->events.front();
  return 0;
}
inline int32_t AInputQueue_preDispatchEvent(AInputQueue*, AInputEvent*) { return 0; }
inline void AInputQueue_finishEvent(AInputQueue* q, AInputEvent*, int handled) {
  ++(handled ? q->handled : q->unhandled);
  q->events.pop_front();
}
inline void AInputQueue_attachLooper(AInputQueue* q, ALooper* looper, int ident, ALooper_callbackFunc callback,
                                     void* data) {
  ALooper_addFd(looper, q->fd, ident, ALOOPER_EVENT_INPUT, callback, data);
}
inline void AInputQueue_detachLooper(AInputQueue* q) { ALooper_removeFd(ALooper_forThread(), q->fd); }
