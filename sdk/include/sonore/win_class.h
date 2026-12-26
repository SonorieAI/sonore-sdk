// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: a window class of this module's own, on Windows.
//
// A plugin is a DLL, and Windows does not remove a DLL's window classes when
// the DLL is unloaded. The class stays until the process ends, and its window
// procedure points at code that is gone. Two things follow:
//
//   * the name must be this module's own. A window made from a class somebody
//     else registered runs their procedure -- freed code, once they have been
//     unloaded. So the module's base address is in the name, and a name that
//     is taken is never shared;
//   * a class left by an EARLIER module at the same address has to go. The
//     loader usually puts a plugin back where it was, so without this every
//     time a plugin was removed and added again one more name was used up. At
//     the sixty-fifth none was left and the editor did not open.
//
// The leftover is removed when the next module registers its own, not as this
// one unloads: static destructors run under the loader lock, where user32 is
// not to be called. Only one module can be at an address, so a class with our
// address in its name and our handle on it, which we have not registered, can
// only be from one that is gone. If a window of it still exists Windows keeps
// the class, and the next name is taken.
#pragma once

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cwchar>
#include <string>

namespace sonore {
namespace windowdetail {

/** Registers `wc` as "<kind>_<module>_<n>" and puts the name in `name`; 0,
 *  and an empty name, when Windows refuses. Call it once per kind and module
 *  and keep the answer. `wc.hInstance` must be the module this code is in.
 *  A background brush belongs to Windows once registered: it is deleted with
 *  the class. */
inline ATOM registerOwnClass(WNDCLASSEXW wc, const wchar_t* kind, std::wstring& name) {
  for (int attempt = 0; attempt < 64; ++attempt) {
    wchar_t buffer[96];
    std::swprintf(buffer, 96, L"%ls_%p_%d", kind, (void*) wc.hInstance, attempt);
    name = buffer;
    wc.lpszClassName = name.c_str();
    ATOM atom = RegisterClassExW(&wc);
    if (!atom && GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
      if (!UnregisterClassW(name.c_str(), wc.hInstance)) continue;
      atom = RegisterClassExW(&wc);
    }
    if (atom) return atom;
    if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) break;
  }
  name.clear();
  return 0;
}

} // namespace windowdetail
} // namespace sonore

#endif // _WIN32
