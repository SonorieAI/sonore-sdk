// SPDX-License-Identifier: Apache-2.0
// Just enough of libjack and libasound to be opened by audio_jack.h and
// audio_alsa.h, for linux_audio_test.cpp. Built twice, once under each name.
//
// They stand in for the parts a real server or sound card decides: how large a
// cycle is, which ports there are, what a device will take.
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

#define EXPORT extern "C" __attribute__((visibility("default")))

// -- JACK --

static int (*g_process)(uint32_t, void*) = nullptr;
static void* g_user = nullptr;
static float g_buffers[2][65536];
static int g_ports = 0;
static char g_connected[2][64];
static int g_connections = 0;

static bool g_noServer = false;

EXPORT void fake_jack_absent(int absent) { g_noServer = absent != 0; }
EXPORT void* jack_client_open(const char*, int, int*) {
  if (g_noServer) return nullptr;
  g_ports = g_connections = 0;
  return &g_user;
}
EXPORT int jack_client_close(void*) { return 0; }
EXPORT int jack_activate(void*) { return 0; }
EXPORT int jack_deactivate(void*) { return 0; }
EXPORT void* jack_port_register(void*, const char*, const char*, unsigned long, unsigned long) {
  return g_ports < 2 ? g_buffers[g_ports++] : nullptr;
}
EXPORT void* jack_port_get_buffer(void* port, uint32_t) { return port; }
EXPORT const char* jack_port_name(void* port) { return port == g_buffers[0] ? "out_1" : "out_2"; }
EXPORT int jack_set_process_callback(void*, int (*process)(uint32_t, void*), void* user) {
  g_process = process;
  g_user = user;
  return 0;
}
EXPORT uint32_t jack_get_sample_rate(void*) { return 48000; }
EXPORT uint32_t jack_get_buffer_size(void*) { return 64; }
EXPORT const char** jack_get_ports(void*, const char*, const char* type, unsigned long) {
  // A MIDI interface, which the server happens to list before the sound card.
  static const char* all[] = {"midi:in_1", "midi:in_2", "system:playback_1", "system:playback_2"};
  const bool audio = type && std::strcmp(type, "32 bit float mono audio") == 0;
  const char** out = (const char**) std::calloc(5, sizeof(char*));
  for (int i = 0; i < (audio ? 2 : 4); ++i) out[i] = all[i + (audio ? 2 : 0)];
  return out;
}
EXPORT int jack_connect(void*, const char*, const char* to) {
  if (std::strncmp(to, "midi:", 5) == 0 || g_connections >= 2) return -1;
  std::strcpy(g_connected[g_connections++], to);
  return 0;
}
EXPORT void jack_free(void* p) { std::free(p); }

/** One cycle of `frames`, as the server's thread would run it. */
EXPORT const float* fake_jack_cycle(uint32_t frames, int port) {
  if (!g_process || frames > 65536) return nullptr;
  if (port == 0) g_process(frames, g_user);
  return g_buffers[port];
}
EXPORT int fake_jack_connections() { return g_connections; }

// -- ALSA --

static char g_opened[64] = "";
static bool g_refuseAll = false;
static std::atomic<bool> g_noMicrophone{false};
static char g_microphone[64] = "";

EXPORT int snd_pcm_open(void** pcm, const char* name, int stream, int) {
  if (stream == 1 && g_noMicrophone) return -19;
  if (std::strcmp(name, "hw:1,0") == 0 || std::strcmp(name, "plughw:1,0") == 0) return -2;
  std::strncpy(g_opened, name, sizeof(g_opened) - 1);
  if (stream == 1) std::strncpy(g_microphone, name, sizeof(g_microphone) - 1);
  *pcm = stream == 1 ? g_microphone : g_opened;
  return 0;
}
EXPORT int snd_pcm_set_params(void*, int format, int, unsigned, unsigned, int, unsigned) {
  // A sound card takes whole numbers. What converts for it is the plug layer,
  // and "pulse" here is one that is configured and does not work.
  if (format == 14 && std::strncmp(g_opened, "hw:", 3) == 0) return -22;
  return g_refuseAll || std::strcmp(g_opened, "pulse") == 0 ? -22 : 0;
}
static std::atomic<bool> g_unplugged{false};
/** The card out of its socket: what plays ends, and nothing opens. */
EXPORT void fake_alsa_unplug(int gone) {
  g_unplugged = gone != 0;
  g_refuseAll = gone != 0;
}
EXPORT long snd_pcm_writei(void*, const void*, unsigned long frames) {
  if (g_unplugged) return -19;
  timespec aWhile{0, 200000};
  nanosleep(&aWhile, nullptr);
  return (long) frames;
}
EXPORT long snd_pcm_readi(void*, void* out, unsigned long frames) {
  if (g_noMicrophone) return -19;
  for (unsigned long i = 0; i < frames * 2; ++i) ((float*) out)[i] = i % 2 ? -0.25f : 0.25f;
  timespec aWhile{0, 1000000};
  nanosleep(&aWhile, nullptr); // a card takes its time
  return (long) frames;
}
EXPORT int snd_pcm_start(void*) { return 0; }
EXPORT int snd_pcm_recover(void*, int error, int) { return error == -19 ? -19 : 0; }
EXPORT int snd_pcm_close(void*) { return 0; }
// A MIDI port: what it is fed comes in, and what goes out is kept.
static uint8_t g_midiIn[256], g_midiOut[1024];
static std::atomic<int> g_midiFed{0}, g_midiRead{0}, g_midiWrote{0}, g_midiOpen{0};

static std::atomic<int> g_midiWaits{-1}; // whether the output would, last anybody said
EXPORT int fake_midi_waits() { return g_midiWaits; }
EXPORT int snd_rawmidi_nonblock(void*, int nonblock) {
  g_midiWaits = nonblock ? 0 : 1;
  return 0;
}
EXPORT int snd_rawmidi_open(void** in, void** out, const char*, int mode) {
  if (out) g_midiWaits = (mode & 2) ? 0 : 1;
  *(in ? in : out) = g_midiOut;
  ++g_midiOpen;
  return 0;
}
EXPORT int snd_rawmidi_close(void*) {
  --g_midiOpen;
  return 0;
}
EXPORT long snd_rawmidi_read(void*, void* out, size_t) {
  if (g_midiRead == g_midiFed) return -11;
  *(uint8_t*) out = g_midiIn[g_midiRead++];
  return 1;
}
EXPORT long snd_rawmidi_write(void*, const void* bytes, size_t n) {
  if (g_midiWrote + n > sizeof(g_midiOut)) return -1;
  std::memcpy(g_midiOut + g_midiWrote, bytes, n);
  g_midiWrote += (int) n;
  return (long) n;
}
EXPORT void fake_midi_feed(const uint8_t* bytes, int n) {
  std::memcpy(g_midiIn + g_midiFed, bytes, (size_t) n);
  g_midiFed += n;
}
EXPORT int fake_midi_written(const uint8_t** bytes) {
  *bytes = g_midiOut;
  return g_midiWrote;
}
EXPORT int fake_midi_open() { return g_midiOpen; }
EXPORT const char* fake_alsa_opened() { return g_opened; }
EXPORT void fake_alsa_unplug_microphone(int gone) { g_noMicrophone = gone != 0; }
EXPORT void fake_alsa_refuse(int all) { g_refuseAll = all != 0; }
