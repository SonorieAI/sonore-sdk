// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: which Apple platform this is -- the Mac, or one of the UIKit ones.
//
// `__APPLE__` says Apple and nothing more: it is defined for macOS, iOS,
// iPadOS, tvOS and visionOS alike. The files that grew up on the Mac test it
// alone and then reach for AppKit, the HAL and NSWindow, none of which exist
// on an iPhone. So the question is asked here, once, through Apple's own
// TargetConditionals.h, and answered as one macro:
//
//   SONORE_IOS   defined on the UIKit platforms (iOS, iPadOS, the iOS
//                simulator, Mac Catalyst is NOT one of them: it has
//                TARGET_OS_IPHONE but takes AppKit's place through UIKit
//                and is not a target this SDK builds).
//   SONORE_MACOS defined on macOS.
//
// The syntax checks (SONORE_APPLE_SYNTAX_CHECK, tests/au_shim) compile the
// Apple files on Windows, where TargetConditionals.h does not exist: they
// read the Mac halves unless SONORE_IOS_SYNTAX_CHECK asks for the iOS ones.
#pragma once

#if defined(__APPLE__) && !defined(SONORE_APPLE_SYNTAX_CHECK)
#include <TargetConditionals.h>
#endif

#if !defined(SONORE_IOS) && !defined(SONORE_MACOS)
#if defined(SONORE_APPLE_SYNTAX_CHECK)
#if defined(SONORE_IOS_SYNTAX_CHECK)
#define SONORE_IOS 1
#else
#define SONORE_MACOS 1
#endif
#elif defined(__APPLE__)
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE && !(defined(TARGET_OS_MACCATALYST) && TARGET_OS_MACCATALYST)
#define SONORE_IOS 1
#else
#define SONORE_MACOS 1
#endif
#endif
#endif

#if defined(__APPLE__) || defined(SONORE_APPLE_SYNTAX_CHECK)
#include <dlfcn.h>

namespace sonore {
namespace apple {

/** Keep the binary holding `inThisImage` loaded until the process ends. Call it
 *  before registering an Objective-C class.
 *
 *  A registered class is the runtime's for good, and its methods are code in
 *  the binary that registered it. A host unloads a plugin when its last
 *  instance goes, and what still had an object of ours then called code that
 *  was no longer there: WebKit delivers a closed page's last messages a moment
 *  after the view is released, and the host went down with them. The next
 *  plugin to be loaded at the same address was no better off, finding the old
 *  class under the name it was about to use.
 *
 *  It is one more reference to the binary, never given back. A plugin rebuilt
 *  while the host runs is another file, and still loads anew. */
inline void stayLoaded(const void* inThisImage) {
  Dl_info info;
  if (dladdr(inThisImage, &info) && info.dli_fname) (void) dlopen(info.dli_fname, RTLD_LAZY | RTLD_NOLOAD);
}

} // namespace apple
} // namespace sonore
#endif
