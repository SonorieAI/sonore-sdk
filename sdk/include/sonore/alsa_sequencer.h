// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: the ports of ALSA's MIDI sequencer, for midi_input.h and midi_output.h.
//
// The kernel writes them out as text, and reading that makes no client and
// opens no device, so the list can be asked for every couple of seconds.
#pragma once

#if defined(__linux__) // Android too, whose MIDI output is this file's with no libasound to find

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace sonore {
namespace alsaseqdetail {

/** Where the kernel lists the sequencer's clients. A test points it elsewhere. */
inline std::string& clientsFile() {
  static std::string file = "/proc/asound/seq/clients";
  return file;
}

/** A keyboard's port, a synth's, or another program's. */
struct Port {
  /** Which way: what can be listened to, or what can be played to. */
  enum Way { plays, listens };
  int client = -1;       ///< The sequencer's number for whose it is.
  int port = -1;         ///< And for which of theirs.
  bool hardware = false; ///< The kernel's, so a thing that is plugged in.
  std::string name;      ///< What a patchbay calls it.
  /** Of a MIDI 2.0 device's: its port 0 is the whole device, and the others
   *  are its groups, whose events come through port 0 as well. */
  bool ump = false;
};

/**
 * Every port anybody may subscribe to in one direction, in the kernel's order.
 *
 *   Client  20 : "Keystation 49" [Kernel Legacy]
 *     Port   0 : "Keystation 49 MIDI 1" (RWeX) [In/Out]
 *
 * The capital R and W say so. Client 0 is the sequencer's own clock and
 * announcements, not an instrument. Empty where there is no sequencer.
 */
inline std::vector<Port> ports(Port::Way way) {
  std::vector<Port> out;
  std::FILE* f = std::fopen(clientsFile().c_str(), "r");
  if (!f) return out;
  char line[512];
  int client = -1;
  bool hardware = false, ump = false;
  while (std::fgets(line, sizeof(line), f)) {
    const char* const open = std::strchr(line, '"');
    const char* const close = std::strrchr(line, '"'); // a name may hold one
    int number = -1;
    if (std::sscanf(line, "Client %d :", &number) == 1) {
      client = number;
      hardware = close && std::strstr(close, "[Kernel") != nullptr;
      ump = close && std::strstr(close, "[Kernel UMP") != nullptr;
    } else if (client > 0 && open && close > open && std::sscanf(line, " Port %d :", &number) == 1 &&
               std::strncmp(close, "\" (", 3) == 0 &&
               (way == Port::plays ? close[3] == 'R' : close[3] != 0 && close[4] == 'W')) {
      out.push_back({client, number, hardware, std::string(open + 1, close), ump});
    }
  }
  std::fclose(f);
  return out;
}

} // namespace alsaseqdetail
} // namespace sonore

#endif // __linux__
