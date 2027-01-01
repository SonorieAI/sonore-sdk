// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: which SDK this is, for code that has to know.
//
// Included by audio.h, so every plugin, tool and browser build sees it. The
// numbers are the CMake project's (project(SonoreSDK VERSION ...) in
// sdk/CMakeLists.txt), package.json's and the agent plugins': `npm run
// release:set` moves them all, and `npm run verify:version` and sdk_tests fail
// when they disagree.
// CHANGELOG.md says what changed between versions; README's "Versions and
// compatibility" says what a version number promises.
//
//   #if SONORE_SDK_VERSION >= 10100   // 1.1.0 or later
//   #endif
#pragma once

#define SONORE_SDK_VERSION_MAJOR 1
#define SONORE_SDK_VERSION_MINOR 1
#define SONORE_SDK_VERSION_PATCH 0
/** "" in a release. "dev" on the way to one, which is what a copy of `develop`
 *  is, and "alpha.1", "beta.1" or "rc.1" in a release to try. */
#define SONORE_SDK_VERSION_PRERELEASE "rc.1"
/** The whole of it: "1.0.0", "1.0.0-rc.1", "1.0.0-dev". */
#define SONORE_SDK_VERSION_STRING "1.1.0-rc.1"
/** One number to compare: major * 10000 + minor * 100 + patch. A pre-release
 *  has the number of the release it leads to. */
#define SONORE_SDK_VERSION \
  (SONORE_SDK_VERSION_MAJOR * 10000 + SONORE_SDK_VERSION_MINOR * 100 + SONORE_SDK_VERSION_PATCH)

/** Marks a part of the public API that is on its way out: still there, still
 *  working, and warned about at every use, for at least one minor release
 *  before the next major removes it. The message says what to use instead and
 *  in which version it was deprecated:
 *
 *    SONORE_DEPRECATED("1.3: use newName()") inline int oldName();
 *
 *  A build that cannot act on the warnings yet defines
 *  SONORE_NO_DEPRECATION_WARNINGS, and the mark becomes nothing. */
#if defined(SONORE_NO_DEPRECATION_WARNINGS)
#define SONORE_DEPRECATED(message)
#else
#define SONORE_DEPRECATED(message) [[deprecated(message)]]
#endif
