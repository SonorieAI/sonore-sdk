// SPDX-License-Identifier: Apache-2.0
// Just enough of libjack and libasound to be opened by audio_jack.h and
// audio_alsa.h, for linux_audio_test.cpp. Built twice, once under each name.
//
// They stand in for the parts a real server or sound card decides: how large a
// cycle is, which ports there are, what a device will take.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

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
static uint32_t g_jackRate = 48000;
EXPORT void fake_jack_rate(int rate) { g_jackRate = (uint32_t) rate; }
EXPORT uint32_t jack_get_sample_rate(void*) { return g_jackRate; }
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
// A MIDI port: what goes out is kept.
static uint8_t g_midiOut[1024];
static std::atomic<int> g_midiWrote{0};

// The sequencer: a port of the program's own, what it is connected from (the
// sequencer's own announcements apart), and events, each of one byte of what is
// fed. A real one holds a whole message or
// a piece of SysEx; the parser may not care.
static std::atomic<int> g_midiWaits{-1}; // whether the output would, last anybody said
static int g_seqOpen = 0, g_seqPipe[2] = {-1, -1};
static char g_seqConnected[256] = "", g_seqClient[64] = "";
static std::atomic<bool> g_seqAnnounces{false};
struct FakeEvent {
  uint8_t head[12]; // the type first
  uint8_t source[2], dest[2];
  uint8_t data[12]; // the byte, or whose port it is about
};
EXPORT int snd_seq_open(void** seq, const char*, int, int mode) {
  g_midiWaits = (mode & 1) ? 0 : 1;
  if (g_seqPipe[0] < 0 && pipe2(g_seqPipe, O_NONBLOCK) != 0) return -1;
  g_seqConnected[0] = 0;
  g_seqAnnounces = false;
  uint8_t left[5];
  while (read(g_seqPipe[0], left, 5) == 5) {
  } // what an earlier one had not read went with it
  *seq = g_seqPipe;
  ++g_seqOpen;
  return 0;
}
EXPORT int snd_seq_close(void*) {
  --g_seqOpen;
  return 0;
}
EXPORT int snd_seq_set_client_name(void*, const char* name) {
  std::strncpy(g_seqClient, name, sizeof(g_seqClient) - 1);
  return 0;
}
EXPORT int snd_seq_create_simple_port(void*, const char*, unsigned caps, unsigned) { return caps == 0x42 || caps == 0x21 ? 0 : -22; }
EXPORT int fake_midi_waits() { return g_midiWaits; }
EXPORT int snd_seq_nonblock(void*, int nonblock) {
  g_midiWaits = nonblock ? 0 : 1;
  return 0;
}
EXPORT int snd_seq_connect_to(void*, int, int client, int port) {
  std::snprintf(g_seqConnected, sizeof(g_seqConnected), "to %d:%d", client, port);
  return 0;
}
/** The real one's events in outline: a message is whole at its last byte, a
 *  SysEx or a piece of 256 of it is one, and it goes to the subscribers, now. */
static uint8_t g_encoding[256];
static int g_encoded = 0, g_encodeNeeds = 0;
EXPORT long snd_midi_event_encode(void*, const unsigned char* bytes, long n, void* event) {
  uint8_t* const e = static_cast<uint8_t*>(event);
  for (long i = 0; i < n; ++i) {
    if (g_encoded == 0 && bytes[i] >= 0x80)
      g_encodeNeeds = bytes[i] == 0xF0 ? 256 : bytes[i] >= 0xF8 ? 1 : (bytes[i] & 0xE0) == 0xC0 ? 2 : 3;
    g_encoding[g_encoded++] = bytes[i];
    if (g_encoded == g_encodeNeeds || (g_encodeNeeds == 256 && bytes[i] == 0xF7)) {
      e[0] = 6;
      e[16] = (uint8_t) (g_encoded - 1);
      g_encoded = 0;
      return i + 1;
    }
  }
  return n;
}
EXPORT void snd_midi_event_reset_encode(void*) { g_encoded = 0; }
EXPORT int snd_seq_event_output_direct(void*, void* event) {
  const uint8_t* const e = static_cast<const uint8_t*>(event);
  if (e[3] != 253 || e[13] != 0 || e[14] != 254 || e[15] != 253) return -22;
  const int n = e[16] + 1;
  if (g_midiWrote + n > (int) sizeof(g_midiOut)) return -11;
  std::memcpy(g_midiOut + g_midiWrote, g_encoding, (size_t) n);
  g_midiWrote += n;
  return n;
}
EXPORT int snd_seq_connect_from(void*, int, int client, int port) {
  if (client == 99) return -16;
  if (client == 0) {
    g_seqAnnounces = port == 1;
    return 0;
  }
  std::snprintf(g_seqConnected + std::strlen(g_seqConnected), sizeof(g_seqConnected) - std::strlen(g_seqConnected),
                "%d:%d ", client, port);
  return 0;
}
EXPORT int snd_seq_poll_descriptors_count(void*, short) { return 1; }
EXPORT int snd_seq_poll_descriptors(void*, struct pollfd* fds, unsigned, short events) {
  fds[0].fd = g_seqPipe[0];
  fds[0].events = events;
  return 1;
}
EXPORT int snd_seq_event_input(void*, void** event) {
  static FakeEvent e;
  uint8_t in[5];
  if (read(g_seqPipe[0], in, 5) != 5) return -11;
  e.source[0] = in[0];
  e.source[1] = in[1];
  e.head[0] = in[2];
  e.data[0] = in[3];
  e.data[1] = in[4];
  *event = &e;
  return 0;
}
EXPORT int snd_midi_event_new(size_t, void** decoder) {
  *decoder = g_seqPipe;
  return 0;
}
EXPORT void snd_midi_event_free(void*) {}
EXPORT void snd_midi_event_no_status(void*, int) {}
EXPORT long snd_midi_event_decode(void*, unsigned char* out, long, const void* event) {
  const FakeEvent* const e = static_cast<const FakeEvent*>(event);
  if (e->head[0] >= 60) return -2; // an announcement is no MIDI
  *out = e->data[0];
  return 1;
}
/** Bytes from one of the sequencer's ports. */
EXPORT void fake_seq_feed(int client, int port, const uint8_t* bytes, int n) {
  for (int i = 0; i < n; ++i) {
    const uint8_t one[5] = {(uint8_t) client, (uint8_t) port, 6, bytes[i], 0};
    if (write(g_seqPipe[1], one, 5) != 5) return;
  }
}
/** A port goes: with it the connection, and whoever listens is told. */
EXPORT void fake_seq_exit(int client, int port) {
  char name[16];
  std::snprintf(name, sizeof(name), "%d:%d ", client, port);
  if (char* const at = std::strstr(g_seqConnected, name))
    std::memmove(at, at + std::strlen(name), std::strlen(at + std::strlen(name)) + 1);
  const uint8_t gone[5] = {0, 1, 64, (uint8_t) client, (uint8_t) port};
  if (g_seqAnnounces && write(g_seqPipe[1], gone, 5) != 5) return;
}
EXPORT const char* fake_seq_connected() { return g_seqConnected; }
EXPORT const char* fake_seq_client() { return g_seqClient; }
EXPORT int fake_seq_open() { return g_seqOpen; }
EXPORT int fake_midi_written(const uint8_t** bytes) {
  *bytes = g_midiOut;
  return g_midiWrote;
}
EXPORT const char* fake_alsa_opened() { return g_opened; }
EXPORT void fake_alsa_unplug_microphone(int gone) { g_noMicrophone = gone != 0; }
EXPORT void fake_alsa_refuse(int all) { g_refuseAll = all != 0; }
