// SPDX-License-Identifier: Apache-2.0
// A stand-in for winmm.dll: MIDI ports that a test plugs in, plays and pulls out.
//
// The SDK loads the real one by name when it runs, so one beside the program is
// the one it gets. Only what the SDK asks for is here, and it keeps winmm's
// rules: a buffer is the driver's from midiInAddBuffer() until it is handed back.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#if defined(_MSC_VER)
#pragma warning(disable : 4273) // the names below are ours to define, not to import
#endif
#include <mmsystem.h>

#include <cstring>
#include <string>
#include <vector>

#include "fake_winmm.h"

static FakeWinmm g;
static std::vector<MIDIHDR*> g_lent, g_queued;
using Callback = void(CALLBACK*)(HMIDIIN, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);
static Callback g_callback = nullptr;
static DWORD_PTR g_instance = 0;
static HMIDIIN const kIn = (HMIDIIN) (INT_PTR) 0x51;
static HMIDIOUT const kOut = (HMIDIOUT) (INT_PTR) 0x52;

static void handBack(UINT message, const uint8_t* bytes, size_t count) {
  if (g_lent.empty()) return; // nowhere to put it, and winmm does not say so
  MIDIHDR* header = g_lent.front();
  g_lent.erase(g_lent.begin());
  if (count > header->dwBufferLength) count = header->dwBufferLength;
  if (count) std::memcpy(header->lpData, bytes, count);
  header->dwBytesRecorded = (DWORD) count;
  header->dwFlags |= MHDR_DONE;
  if (g_callback) g_callback(kIn, message, g_instance, (DWORD_PTR) header, 0);
}

// In 32 bits a __stdcall function is exported as _name@bytes; the real
// winmm.dll exports the plain name, which is what is looked up.
#if defined(_M_IX86) && defined(_MSC_VER)
#define PLAIN_NAME __pragma(comment(linker, "/EXPORT:" __FUNCTION__ "=" __FUNCDNAME__))
#else
#define PLAIN_NAME
#endif

extern "C" {
__declspec(dllexport) FakeWinmm* fakeWinmm() { return &g; }
__declspec(dllexport) void fakeShort(uint32_t packed) {
  if (g_callback) g_callback(kIn, MIM_DATA, g_instance, packed, 0);
}
__declspec(dllexport) void fakeLong(int broken, const uint8_t* bytes, size_t count) {
  handBack(broken ? MIM_LONGERROR : MIM_LONGDATA, bytes, count);
}
/** The cable pulled out: the driver lets go of the port by itself. */
__declspec(dllexport) void fakeUnplugged() {
  if (g_callback) g_callback(kIn, MIM_CLOSE, g_instance, 0, 0);
}
__declspec(dllexport) int fakeLent() { return (int) g_lent.size(); }

__declspec(dllexport) UINT WINAPI midiInGetNumDevs() { PLAIN_NAME return (UINT) g.numInputs; }
__declspec(dllexport) MMRESULT WINAPI midiInGetDevCapsW(UINT_PTR i, LPMIDIINCAPSW caps, UINT) { PLAIN_NAME
  if (i >= (UINT_PTR) g.numInputs) return MMSYSERR_BADDEVICEID;
  std::memset(caps, 0, sizeof(*caps));
  lstrcpynW(caps->szPname, g.inputs[i], MAXPNAMELEN);
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiInOpen(LPHMIDIIN out, UINT id, DWORD_PTR callback,
                                                 DWORD_PTR instance, DWORD) { PLAIN_NAME
  if (id >= (UINT) g.numInputs) return MMSYSERR_BADDEVICEID;
  if (g.inputOpen) return MMSYSERR_ALLOCATED;
  g_callback = (Callback) callback;
  g_instance = instance;
  g.inputOpen = 1;
  g.openedInput = (int) id;
  *out = kIn;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiInStart(HMIDIIN) { PLAIN_NAME return MMSYSERR_NOERROR; }
__declspec(dllexport) MMRESULT WINAPI midiInStop(HMIDIIN) { PLAIN_NAME return MMSYSERR_NOERROR; }
__declspec(dllexport) MMRESULT WINAPI midiInReset(HMIDIIN) { PLAIN_NAME
  while (!g_lent.empty()) handBack(MIM_LONGDATA, nullptr, 0);
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiInClose(HMIDIIN) { PLAIN_NAME
  if (!g_lent.empty()) return MIDIERR_STILLPLAYING;
  if (g_callback) g_callback(kIn, MIM_CLOSE, g_instance, 0, 0);
  g_callback = nullptr;
  g.inputOpen = 0;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiInPrepareHeader(HMIDIIN, LPMIDIHDR h, UINT) { PLAIN_NAME
  h->dwFlags |= MHDR_PREPARED;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiInUnprepareHeader(HMIDIIN, LPMIDIHDR h, UINT) { PLAIN_NAME
  for (MIDIHDR* lent : g_lent)
    if (lent == h) return MIDIERR_STILLPLAYING;
  h->dwFlags &= ~(DWORD) MHDR_PREPARED;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiInAddBuffer(HMIDIIN, LPMIDIHDR h, UINT) { PLAIN_NAME
  if (!(h->dwFlags & MHDR_PREPARED)) return MIDIERR_UNPREPARED;
  h->dwFlags &= ~(DWORD) MHDR_DONE;
  g_lent.push_back(h);
  return MMSYSERR_NOERROR;
}

/** Everything queued reaches the other end, read now, as a driver reads it. */
__declspec(dllexport) void fakeSent() {
  for (MIDIHDR* h : g_queued) {
    ++g.longSent;
    const uint8_t* bytes = (const uint8_t*) h->lpData;
    g.longBytes.assign(bytes, bytes + h->dwBufferLength);
    h->dwFlags |= MHDR_DONE;
  }
  g_queued.clear();
}
__declspec(dllexport) UINT WINAPI midiOutGetNumDevs() { PLAIN_NAME return 1; }
__declspec(dllexport) MMRESULT WINAPI midiOutGetDevCapsW(UINT_PTR, LPMIDIOUTCAPSW caps, UINT) { PLAIN_NAME
  std::memset(caps, 0, sizeof(*caps));
  lstrcpynW(caps->szPname, L"Module", MAXPNAMELEN);
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiOutOpen(LPHMIDIOUT out, UINT, DWORD_PTR, DWORD_PTR,
                                                  DWORD) { PLAIN_NAME
  *out = kOut;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiOutShortMsg(HMIDIOUT, DWORD packed) { PLAIN_NAME
  g.lastShort = packed;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiOutPrepareHeader(HMIDIOUT, LPMIDIHDR h, UINT) { PLAIN_NAME
  h->dwFlags |= MHDR_PREPARED;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiOutUnprepareHeader(HMIDIOUT, LPMIDIHDR h, UINT) { PLAIN_NAME
  for (MIDIHDR* queued : g_queued)
    if (queued == h) {
      ++g.touched;
      return MIDIERR_STILLPLAYING;
    }
  h->dwFlags &= ~(DWORD) MHDR_PREPARED;
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiOutLongMsg(HMIDIOUT, LPMIDIHDR h, UINT) { PLAIN_NAME
  if (!(h->dwFlags & MHDR_PREPARED)) return MIDIERR_UNPREPARED;
  g_queued.push_back(h);
  if (!g.slowCable) fakeSent();
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiOutReset(HMIDIOUT) { PLAIN_NAME
  ++g.outputResets;
  for (MIDIHDR* h : g_queued) h->dwFlags |= MHDR_DONE; // handed back unsent
  g_queued.clear();
  return MMSYSERR_NOERROR;
}
__declspec(dllexport) MMRESULT WINAPI midiOutClose(HMIDIOUT) { PLAIN_NAME return MMSYSERR_NOERROR; }
}
