// SPDX-License-Identifier: Apache-2.0
//
// text/uri-list into file paths, and back: what a Linux desktop sends when
// files are dropped on a window.
//
// Its own header, though only the X11 window uses it, because it reads bytes
// another program wrote and window_x11.h compiles on Linux alone. From here
// every platform tests it and the fuzzer reaches it.
#pragma once

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace sonore {
namespace gfx {
namespace detail {

inline int uriHexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/** Whether `text` has `word` at `at`, in either case, ASCII only: schemes and
 *  host names are case-insensitive and paths are not. */
inline bool hasWordAt(const std::string& text, size_t at, const std::string& word) {
  if (at > text.size() || word.size() > text.size() - at) return false;
  const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? (char) (c + 32) : c; };
  for (size_t i = 0; i < word.size(); ++i)
    if (lower(text[at + i]) != lower(word[i])) return false;
  return true;
}

/**
 * The files on this machine that a text/uri-list names, as absolute paths.
 *
 * The format is RFC 2483: CRLF-separated URIs, and lines beginning with # are
 * comments. Every desktop sends file:// URIs with percent-encoding, so a
 * folder called "My Samples" arrives as My%20Samples and a peer that did not
 * decode it would hand the plugin a path that does not exist.
 *
 * What is not a file here is left out rather than passed along as if it were:
 * a link dragged out of a browser is a uri-list too, and so is a file on
 * another machine. `thisHost` is this one's name, which some file managers
 * write between the slashes; an empty host and "localhost" always mean here.
 */
inline std::vector<std::string> filePathsFromUriList(const char* data, size_t length,
                                                     const std::string& thisHost = {}) {
  std::vector<std::string> out;
  if (!data) return out;
  // A NUL ends a line as well: some sources count the string's terminator in.
  const auto endsLine = [](char c) { return c == '\r' || c == '\n' || c == '\0'; };
  size_t i = 0;
  while (i < length) {
    size_t end = i;
    while (end < length && !endsLine(data[end])) ++end;
    std::string line(data + i, end - i);
    i = end;
    while (i < length && endsLine(data[i])) ++i;
    if (line.empty() || line[0] == '#') continue;

    if (hasWordAt(line, 0, "file:")) {
      line.erase(0, 5);
      if (line.compare(0, 2, "//") == 0) {
        // file://host/path. The host runs to the next slash, so a machine
        // called "localhostess" is not this one with a strange path.
        const size_t slash = line.find('/', 2);
        if (slash == std::string::npos) continue;
        const std::string host = line.substr(2, slash - 2);
        const auto isHost = [&](const std::string& name) {
          return host.size() == name.size() && hasWordAt(host, 0, name);
        };
        if (!host.empty() && !isHost("localhost") && !isHost(thisHost)) continue;
        line.erase(0, slash);
      }
    }
    // Any other scheme fails this, and so does a path relative to nothing. A
    // bare absolute path is not a URI, and is plain enough to take.
    if (line.empty() || line[0] != '/') continue;

    std::string decoded;
    decoded.reserve(line.size());
    bool hasNul = false;
    for (size_t k = 0; k < line.size(); ++k) {
      if (line[k] == '%' && k + 2 < line.size()) {
        const int hi = uriHexDigit(line[k + 1]), lo = uriHexDigit(line[k + 2]);
        if (hi >= 0 && lo >= 0) {
          hasNul = hasNul || (hi == 0 && lo == 0);
          decoded.push_back((char) (hi * 16 + lo));
          k += 2;
          continue;
        }
      }
      decoded.push_back(line[k]);
    }
    // No file name holds a NUL. "/etc/passwd%00.wav" ends in .wav to whoever
    // checks it, and at the NUL to whoever opens it.
    if (!hasNul) out.push_back(std::move(decoded));
  }
  return out;
}

/** `paths`, which are absolute, as a text/uri-list. Everything but what RFC
 *  3986 leaves alone is percent-encoded, byte by byte. */
inline std::string uriListFromFilePaths(const std::vector<std::string>& paths) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (const std::string& path : paths) {
    out += "file://";
    for (const char c : path) {
      const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                         c == '/' || c == '-' || c == '.' || c == '_' || c == '~';
      if (plain) {
        out += c;
      } else {
        out += '%';
        out += hex[((unsigned char) c) >> 4];
        out += hex[((unsigned char) c) & 15];
      }
    }
    out += "\r\n";
  }
  return out;
}

} // namespace detail
} // namespace gfx
} // namespace sonore
