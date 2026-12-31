// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: a libcurl whose every transfer meets a closed
// connection, for system_test on Linux.
//
// An older libcurl gives OpenSSL the socket itself, and OpenSSL writes to it
// with a plain write(): SIGPIPE, once the server has closed. Told not to
// use signals (CURLOPT_NOSIGNAL, which a library in a host's process must
// say), it leaves that to the program. This one does the same write, in the
// transfer and again in the cleanup, where the real one says goodbye.
#include <sys/socket.h>
#include <unistd.h>

#define FIXTURE_API extern "C" __attribute__((visibility("default")))

namespace {
int g_handle = 0; // only its address is used

void writeToClosedConnection() {
  int ends[2];
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) return;
  ::close(ends[1]);
  if (::write(ends[0], "x", 1) != 1) { /* what it is for */ }
  ::close(ends[0]);
}
} // namespace

FIXTURE_API int curl_global_init(long) { return 0; }
FIXTURE_API void* curl_easy_init() { return &g_handle; }
FIXTURE_API int curl_easy_setopt(void*, int, ...) { return 0; }
FIXTURE_API int curl_easy_perform(void*) {
  writeToClosedConnection();
  return 55; // CURLE_SEND_ERROR
}
FIXTURE_API void curl_easy_cleanup(void*) { writeToClosedConnection(); }
FIXTURE_API const char* curl_easy_strerror(int) { return "stand-in: the server is gone"; }
FIXTURE_API void* curl_slist_append(void*, const char*) { return &g_handle; }
FIXTURE_API void curl_slist_free_all(void*) {}
