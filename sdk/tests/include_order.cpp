// SPDX-License-Identifier: Apache-2.0
// Nothing here is run. A header has to compile whatever came before it, and
// that shows only with nothing before it, or with the wrong thing: Xlib.h's
// macros, or a codec that kept the C library's names to itself. Built once for
// each order; see CMakeLists.txt. The one exception is Xlib.h itself, included
// ahead of the SDK by the user: docs/guides/native-editor.md says to put it
// after.
#if SONORE_INCLUDE_ORDER == 1
#include <sonore/audiofile_codecs.h> // then the standard library, which wants its own uint8_t
#include <atomic>
#include <cassert>
#elif SONORE_INCLUDE_ORDER == 2
#include <sonore/gfx/native_editor.h> // Xlib.h, on Linux
#elif SONORE_INCLUDE_ORDER == 3
#include <sonore/resample.h>
#elif SONORE_INCLUDE_ORDER == 4
#include <sonore/turtle.h>
#elif SONORE_INCLUDE_ORDER == 5
#include <sonore/impulse.h>
#endif
#include <cassert>
#include <sonore/dsp.h>
#include <sonore/gui.h>
#include <sonore/javascript.h>

int sonoreIncludeOrder() {
  assert(sizeof(std::uint8_t) == 1);
  return (int) sizeof(sonore::JavascriptEngine);
}
