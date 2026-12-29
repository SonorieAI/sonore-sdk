// SPDX-License-Identifier: Apache-2.0
// See ../jni.h. An output that opens, or refuses to, and says whether it runs.
#pragma once
#include <cstdint>
typedef int32_t aaudio_result_t;
typedef int32_t aaudio_direction_t;
typedef int32_t aaudio_data_callback_result_t;
enum {
  AAUDIO_OK = 0, AAUDIO_CALLBACK_RESULT_CONTINUE = 0, AAUDIO_DIRECTION_OUTPUT = 0, AAUDIO_DIRECTION_INPUT = 1,
  AAUDIO_FORMAT_PCM_FLOAT = 2, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12, AAUDIO_SHARING_MODE_EXCLUSIVE = 0,
  AAUDIO_USAGE_MEDIA = 1, AAUDIO_CONTENT_TYPE_MUSIC = 2, AAUDIO_INPUT_PRESET_UNPROCESSED = 9
};
struct AAudioStream { bool running = false; };
struct AAudioStreamBuilder {};
typedef aaudio_data_callback_result_t (*AAudioStream_dataCallback)(AAudioStream*, void*, void*, int32_t);
typedef void (*AAudioStream_errorCallback)(AAudioStream*, void*, aaudio_result_t);
/** The streams that run now. */
inline int& fakeAAudioRunning() {
  static int n = 0;
  return n;
}
/** Whether no stream opens. */
inline bool& fakeAAudioRefuses() {
  static bool refuses = false;
  return refuses;
}
/** Who fills the stream that was built last. */
struct FakeAAudioFilling { AAudioStream_dataCallback call = nullptr; void* user = nullptr; };
inline FakeAAudioFilling& fakeAAudioFilling() {
  static FakeAAudioFilling f;
  return f;
}
/** One block, which Android asks for on a thread of its own. */
inline void fakeAAudioBlock() {
  static float out[2 * 192];
  if (fakeAAudioRunning() > 0 && fakeAAudioFilling().call)
    fakeAAudioFilling().call(nullptr, fakeAAudioFilling().user, out, 192);
}
inline aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder** out) {
  *out = new AAudioStreamBuilder();
  return AAUDIO_OK;
}
inline aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder* b) {
  delete b;
  return AAUDIO_OK;
}
inline aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder*, AAudioStream** out) {
  if (fakeAAudioRefuses()) return -889; // AAUDIO_ERROR_UNAVAILABLE
  *out = new AAudioStream();
  return AAUDIO_OK;
}
inline void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder*, int32_t) {}
inline void AAudioStreamBuilder_setContentType(AAudioStreamBuilder*, int32_t) {}
inline void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder*, AAudioStream_dataCallback call, void* user) {
  fakeAAudioFilling().call = call;
  fakeAAudioFilling().user = user;
}
inline void AAudioStreamBuilder_setDirection(AAudioStreamBuilder*, aaudio_direction_t) {}
inline void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder*, AAudioStream_errorCallback, void*) {}
inline void AAudioStreamBuilder_setFormat(AAudioStreamBuilder*, int32_t) {}
inline void AAudioStreamBuilder_setInputPreset(AAudioStreamBuilder*, int32_t) {}
inline void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder*, int32_t) {}
inline void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder*, int32_t) {}
inline void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder*, int32_t) {}
inline void AAudioStreamBuilder_setUsage(AAudioStreamBuilder*, int32_t) {}
inline aaudio_result_t AAudioStream_requestStart(AAudioStream* s) {
  if (!s->running) ++fakeAAudioRunning();
  s->running = true;
  return AAUDIO_OK;
}
inline aaudio_result_t AAudioStream_requestStop(AAudioStream* s) {
  if (s->running) --fakeAAudioRunning();
  s->running = false;
  return AAUDIO_OK;
}
inline aaudio_result_t AAudioStream_close(AAudioStream* s) {
  AAudioStream_requestStop(s);
  delete s;
  return AAUDIO_OK;
}
inline int32_t AAudioStream_getChannelCount(AAudioStream*) { return 2; }
inline int32_t AAudioStream_getFramesPerBurst(AAudioStream*) { return 192; }
inline int32_t AAudioStream_getSampleRate(AAudioStream*) { return 48000; }
inline int32_t AAudioStream_getSharingMode(AAudioStream*) { return 1; }
inline int32_t AAudioStream_getXRunCount(AAudioStream*) { return 0; }
inline aaudio_result_t AAudioStream_setBufferSizeInFrames(AAudioStream*, int32_t frames) { return frames; }
inline const char* AAudio_convertResultToText(aaudio_result_t) { return "AAudio error"; }
