# SPDX-License-Identifier: Apache-2.0
# Sonore SDK: our own audio plugin framework.
#
# No framework dependency. The third-party code is vendored under third_party/:
# the CLAP, VST3 (C ABI) and LV2 headers, and the minimp3 and stb_vorbis
# decoders (see THIRD_PARTY_NOTICES.md). Everything in include/sonore is ours.
#
#   add_subdirectory(sdk)
#   sonore_add_clap(MyPlugin SOURCES plugin.cpp)
#
# produces MyPlugin.clap, ready to drop in the host's CLAP folder; see
# sonore_add_plugin() in cmake/SonoreSDKHelpers.cmake for every format from
# one compile.
cmake_minimum_required(VERSION 3.21)
# The first number this project has carried. 1.0.0 because it has been the
# only framework behind a shipping product since 2026-08-25, validated by the
# industry tools on every format it claims; a 0.x would be false modesty on a
# library that people are already selling plugins built with.
#
# Built by itself, the example plugins load on other computers than this one:
# the C++ runtime inside them on Windows, and macOS 11 or later on a Mac (for
# this Mac's processor: CI has one of each to build on). The project
# sonore_new_plugin.cmake writes does the same. A project that adds this folder
# keeps its own settings.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  endif()
  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin" AND NOT CMAKE_SYSTEM_NAME AND NOT CMAKE_TOOLCHAIN_FILE
     AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET AND NOT DEFINED ENV{MACOSX_DEPLOYMENT_TARGET})
    set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "The oldest macOS the plugins load on")
  endif()
endif()
project(SonoreSDK VERSION 1.1.0 LANGUAGES CXX)
# Threads::Threads rather than a literal -lpthread: on Android the threads
# are in libc, and there is no libpthread to find.
find_package(Threads REQUIRED)

# ── The SDK itself: header-only, so an INTERFACE target ──────────────────────
set(SONORE_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE INTERNAL "Sonore SDK root")
# Where the headers are installed (see "Installing" below), which whoever
# packages the SDK may choose: the target said "include" whatever they did.
# Only the SDK's own build installs; a project that adds this folder does not
# get those cache entries.
set(_sonore_installed_headers include)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include(GNUInstallDirs)
  set(_sonore_installed_headers "${CMAKE_INSTALL_INCLUDEDIR}")
endif()
add_library(sonore_sdk INTERFACE)
# BUILD_INTERFACE / INSTALL_INTERFACE: a source-tree path baked into an
# exported target is a configure error at install(EXPORT), and rightly: a
# consumer's machine has no C:/dev/sonore-sdk. Installed, both header sets
# land in one include dir, so one INSTALL_INTERFACE entry covers them.
target_include_directories(sonore_sdk INTERFACE
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/third_party/clap/include>"
  "$<INSTALL_INTERFACE:${_sonore_installed_headers}>")
target_compile_features(sonore_sdk INTERFACE cxx_std_17)

# The headers start threads (host.h, thread_pool.h, net.h), and before glibc
# 2.34 those are in a library of their own: on Debian 11 or RHEL 8 a program
# that hosts plugins did not link. Empty where the C library has them. By name
# rather than Threads::Threads, which only this folder and those below it can
# see; and SonoreSDKConfig.cmake asks again on the consumer's system.
if(UNIX AND NOT APPLE AND CMAKE_THREAD_LIBS_INIT)
  target_link_libraries(sonore_sdk INTERFACE "$<BUILD_INTERFACE:${CMAKE_THREAD_LIBS_INIT}>")
endif()

# MSVC mangles UTF-8 literals without /utf-8, and sellers build with stock MSVC.
#
# Both flags are this BUILD's, not the export's. Written into the installed
# targets they were the decision of whatever compiler configured the install:
# an SDK installed with MSVC handed /utf-8 and /bigobj to a MinGW g++ project,
# which read them as file names. SonoreSDKConfig.cmake adds them again by the
# consumer's own compiler.
if(MSVC)
  target_compile_options(sonore_sdk INTERFACE $<BUILD_INTERFACE:/utf-8>)
  # A Debug object holds a section per inline function, and COFF counts them
  # in sixteen bits: sdk_tests stopped compiling in Debug (C1128) -- the
  # configuration Visual Studio builds when none is named -- and a plugin
  # compiling every format into one object is heading the same way. /bigobj
  # only widens the count.
  target_compile_options(sonore_sdk INTERFACE $<BUILD_INTERFACE:/bigobj>)
  # fopen/getenv/sscanf are the portable calls, and the CRT's "unsafe" notices
  # about them are noise MSVC hides in its default project settings but
  # clang-cl prints 400 times over.
  target_compile_definitions(sonore_sdk INTERFACE _CRT_SECURE_NO_WARNINGS)
endif()

# The same floating point on every machine. GCC and Clang CONTRACT a*b + c
# into one fused multiply-add wherever the target has the instruction -- every
# arm64 CPU, and x86 built with -mfma -- and a fused result is rounded once
# where the written expression is rounded twice. The browser build never
# contracts (WebAssembly has no FMA), so a plugin on Apple Silicon computed
# different bits from its own preview, and the first macOS test run found it
# everywhere two paths are meant to agree exactly: an APVTS default snapped
# to its 0.1 grid read -60 + 600 * 0.1f as 8.9e-7 instead of 0, the polyphase
# oversampler stopped matching its direct form, a filter given a fallback rate
# stopped matching one given that rate. Off, every compiler rounds as written.
# A build-interface flag for the reason /utf-8 is; SonoreSDKConfig.cmake adds
# it again by the consumer's own compiler.
#
# clang-cl too, which CMake counts as MSVC and so was skipped: it contracts by
# default like any clang, and it needs no FMA instruction to do damage. The
# optimiser FOLDS a contracted a*b + c whose operands it knows as one fused
# operation, while the same expression computed at run time rounds twice -- so
# a value came out differently depending on whether a caller's constants were
# inlined into it. ReverbAudioSource and a Reverb run by hand on the same input
# drifted apart 383 samples into the tail, on clang-cl alone.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  if(MSVC)
    target_compile_options(sonore_sdk INTERFACE $<BUILD_INTERFACE:/clang:-ffp-contract=off>)
  else()
    target_compile_options(sonore_sdk INTERFACE $<BUILD_INTERFACE:-ffp-contract=off>)
  endif()
endif()

# advapi32 is the registry, and the registry is where a licensed build reads
# MachineGuid (sonore/license_runtime.h). Linked for EVERY Windows build, not
# just a GUI one: the licence gate is what the DSP path uses, and a headless
# marketplace build needs it exactly as much.
if(WIN32)
  target_link_libraries(sonore_sdk INTERFACE advapi32)
endif()

# ── The webview interface ────────────────────────────────────────────────────
# A plugin with a page of its own (SONORE_UI_HTML) shows it in an OS webview.
# Windows uses Edge WebView2, whose SDK is fetched at configure time (see
# cmake/FetchWebView2.cmake) rather than vendored: the static loader is ~10 MB
# per architecture. SONORE_GUI=OFF leaves the webview out, and the download
# with it, which is what CI without network wants; the SDK-drawn native editor
# is not part of this switch and still opens.
option(SONORE_GUI "Build the webview interface" ON)

if(SONORE_GUI AND WIN32)
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchWebView2.cmake")
  # uiautomationcore is the accessibility provider (gfx/uia_win32.h) and
  # oleaut32 the BSTR/SAFEARRAY helpers it answers with. Both ship with
  # Windows. MSVC picks them up from #pragma comment(lib) in the header too;
  # this is here so a build with any other compiler works the same.
  # The WebView2 target is fetched into THIS build and is not exportable: a
  # target file cannot carry a .lib that lives in our _deps. BUILD_INTERFACE
  # here, and SonoreSDKConfig.cmake runs the same fetch in the consumer's
  # build and links it there, so an installed SDK gets WebView2 the way we do.
  target_link_libraries(sonore_sdk INTERFACE $<BUILD_INTERFACE:sonore_webview2> uiautomationcore oleaut32)
elseif(SONORE_GUI AND CMAKE_SYSTEM_NAME STREQUAL "iOS")
  # The same WKWebView on iOS, and UIKit where the Mac has AppKit: the native
  # editor's view (gfx/window_uikit.h), its display link (QuartzCore), its
  # images (CoreGraphics).
  target_link_libraries(sonore_sdk INTERFACE "-framework WebKit" "-framework UIKit" "-framework Foundation"
    "-framework CoreGraphics" "-framework QuartzCore" "-framework AVFoundation" objc)
elseif(SONORE_GUI AND APPLE)
  # WKWebView is driven through the Objective-C runtime, so there is no .mm file
  # and no mixed-language build: just the frameworks.
  target_link_libraries(sonore_sdk INTERFACE
    "-framework WebKit" "-framework Cocoa" "-framework Foundation" objc)
elseif(SONORE_GUI AND UNIX)
  # GTK and WebKitGTK are dlopened at RUNTIME (see webview_gtk.h): webkit2gtk
  # 4.1 and 4.0 cannot share a process, and linking either would make the plugin
  # refuse to load on half the distributions. Only libdl is needed at link time,
  # which means the SDK also builds on a machine with no GTK dev packages.
  target_link_libraries(sonore_sdk INTERFACE ${CMAKE_DL_LIBS})
elseif(SONORE_GUI)
  message(STATUS "Sonore GUI: no webview backend for this platform yet: "
                 "plugins build headless (hosts show generic controls)")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # system_font.h asks fontconfig at run time, with or without a webview.
  target_link_libraries(sonore_sdk INTERFACE ${CMAKE_DL_LIBS})
endif()
if(ANDROID)
  # AAudio for the standalone's audio, the NDK's native window, input and
  # activity for its window, and the log for what a phone has instead of a
  # terminal. System libraries every device has from Android 9 on.
  target_link_libraries(sonore_sdk INTERFACE aaudio android log)
  # Segments that a phone with 16 KB pages can map. NDK r28 and later link them
  # so by themselves; r27 and older align them to 4 KB, which such a phone runs
  # with a warning at best and Google Play no longer takes.
  target_link_options(sonore_sdk INTERFACE "LINKER:-z,max-page-size=16384" "LINKER:-z,common-page-size=16384")
endif()
if(APPLE)
  # The audio and MIDI headers call CoreAudio, AudioToolbox and CoreMIDI
  # directly (system_volume.h, system_audio_format.h, the device and MIDI
  # backends), so anything that includes them links these, GUI or not: the
  # first macOS CI run failed to link audio_io_test without them. The plugin
  # helpers name them as well; the linker takes each once.
  target_link_libraries(sonore_sdk INTERFACE "-framework AudioToolbox"
    "-framework CoreAudio" "-framework CoreMIDI" "-framework CoreFoundation" objc)
  # The AudioUnit framework is the Mac's alone: on iOS its API is in
  # AudioToolbox, and asking for it fails the link.
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
    target_link_libraries(sonore_sdk INTERFACE "-framework AudioUnit")
  endif()
endif()

# ── The sonore_add_* helpers ─────────────────────────────────────────────────
# In their own module so that an INSTALLED SDK ships them: find_package()
# users get sonore_add_clap() and friends from SonoreSDKConfig.cmake, which
# includes the same file. See the note at the top of it.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/SonoreSDKHelpers.cmake")

# The example builds only when the SDK is the top-level project, so a generated
# plugin embedding the SDK never pays for it. A phone or tablet build takes its
# own list (tests/mobile.cmake): the desktop one drives every format with a
# desktop host.
set(SONORE_MOBILE FALSE)
if(ANDROID OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(SONORE_MOBILE TRUE)
endif()
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND SONORE_MOBILE)
  include("${CMAKE_CURRENT_SOURCE_DIR}/tests/mobile.cmake")
elseif(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  # The saturator and the synth -- the two every validator and host test
  # exercises -- are built the way the farm builds a plugin: ONE compile, one
  # bundle per format (sonore_add_plugin). The rest stay one target per
  # format, so both ways of using the helpers are proven on every run.
  # AAX builds only where SONORE_AAX_SDK_ROOT points at Avid's SDK, which
  # this repository does not carry; elsewhere sonore_add_aax() says it skipped.
  # AUv3 beside AUv2 on Apple, each under its own subtype (Sat1/Sat3): one
  # component per code is what a Mac host expects.
  sonore_add_plugin(SonoreSaturator SOURCES examples/saturator/plugin.cpp
    CLAP SonoreSaturator VST3 SonoreSaturatorVST3 AU SonoreSaturatorAU LV2 SonoreSaturatorLV2
    AAX SonoreSaturatorAAX AUV3 SonoreSaturatorAUv3
    AU_NAME "Sonore Saturator" AU_SUBTYPE "Sat1" AU_MANUFACTURER "Sonr" AU_VENDOR "Sonorie" AUV3_SUBTYPE "Sat3"
    AAX_MANUFACTURER "Sonr" AAX_PRODUCT "Sat1")
  sonore_add_plugin(SonoreSynth SOURCES examples/synth/plugin.cpp
    CLAP SonoreSynth VST3 SonoreSynthVST3 AU SonoreSynthAU LV2 SonoreSynthLV2
    AAX SonoreSynthAAX AUV3 SonoreSynthAUv3
    AU_NAME "Sonore Synth" AU_SUBTYPE "Syn1" AU_TYPE "aumu" AU_MANUFACTURER "Sonr" AU_VENDOR "Sonorie" AUV3_SUBTYPE "Syn3"
    AAX_MANUFACTURER "Sonr" AAX_PRODUCT "Syn1")
  sonore_add_clap(SonoreDucker SOURCES examples/ducker/plugin.cpp)
  sonore_add_clap(SonoreTrim SOURCES examples/trim/plugin.cpp)
  sonore_add_clap(SonoreSplitter SOURCES examples/splitter/plugin.cpp)
  sonore_add_clap(SonoreArp SOURCES examples/arp/plugin.cpp)
  sonore_add_clap(SonoreSampler SOURCES examples/sampler/plugin.cpp)
  sonore_add_clap(SonoreReverb SOURCES examples/reverb/plugin.cpp)
  # A face drawn with three.js, served from a folder (sonore_add_ui). three.js
  # is fetched at configure, pinned and checked (examples/three/three.cmake);
  # offline, or with SONORE_EXAMPLE_THREE=OFF, the example is skipped.
  option(SONORE_EXAMPLE_THREE "Build examples/three (fetches three.js from npm at configure)" ON)
  if(SONORE_EXAMPLE_THREE)
    include("${CMAKE_CURRENT_SOURCE_DIR}/examples/three/three.cmake")
    if(SONORE_THREE_UI)
      sonore_add_plugin(SonoreThree SOURCES examples/three/plugin.cpp
        CLAP SonoreThree VST3 SonoreThreeVST3
        UI_DIR "${SONORE_THREE_UI}" UI_ENTRY index.html)
      sonore_add_standalone(SonoreThreeApp SOURCES examples/three/plugin.cpp
        UI_DIR "${SONORE_THREE_UI}" UI_ENTRY index.html)
      if(WIN32 AND SONORE_GUI)
        add_test(NAME clap_three COMMAND clap_host_test $<TARGET_FILE:SonoreThree> --expect-web-editor)
      endif()
    endif()
  endif()
  # The two examples that put the newer pieces together. The showcase is a
  # plugin with a NATIVE editor of its own -- APVTS attachments, menus, an SVG
  # logo, a JPEG backdrop, a typed curve -- built like the saturator: one
  # compile, every format. The player is an APPLICATION, not a plugin: a
  # DocumentWindow, the AudioSource chain and the OS's audio device.
  sonore_add_plugin(SonoreShowcase SOURCES examples/showcase/plugin.cpp
    CLAP SonoreShowcase VST3 SonoreShowcaseVST3 AU SonoreShowcaseAU LV2 SonoreShowcaseLV2
    AAX SonoreShowcaseAAX
    AU_NAME "Sonore Showcase" AU_SUBTYPE "Shw1" AU_MANUFACTURER "Sonr" AU_VENDOR "Sonorie"
    AAX_MANUFACTURER "Sonr" AAX_PRODUCT "Shw1")
  # The AAX paths the three above do not reach: the key input, MIDI out, and
  # aux output stems. Only with the SDK, so a build without it says "skipped"
  # three times rather than six.
  if(SONORE_AAX_SDK_ROOT)
    sonore_add_aax(SonoreDuckerAAX SOURCES examples/ducker/plugin.cpp
      MANUFACTURER "Sonr" PRODUCT "Dck1")
    sonore_add_aax(SonoreArpAAX SOURCES examples/arp/plugin.cpp
      MANUFACTURER "Sonr" PRODUCT "Arp1")
    sonore_add_aax(SonoreSplitterAAX SOURCES examples/splitter/plugin.cpp
      MANUFACTURER "Sonr" PRODUCT "Spl1")
  endif()
  add_executable(SonorePlayer examples/player/main.cpp)
  target_link_libraries(SonorePlayer PRIVATE sonore_sdk)
  if(WIN32)
    # WASAPI is COM; shell32 tells the OS about recent files.
    target_link_libraries(SonorePlayer PRIVATE ole32 shell32)
  elseif(APPLE)
    target_link_libraries(SonorePlayer PRIVATE "-framework AudioToolbox" "-framework AudioUnit"
      "-framework CoreAudio" "-framework CoreFoundation" "-framework Cocoa" objc)
  elseif(UNIX)
    target_link_libraries(SonorePlayer PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  endif()

  enable_testing()

  # The AAX wrapper's data model, against Avid's own library.
  if(TARGET sonore_aax_library)
    add_executable(aax_test tests/aax_test.cpp)
    target_link_libraries(aax_test PRIVATE sonore_sdk sonore_aax_library)
    add_test(NAME aax COMMAND aax_test)
    add_executable(aax_layout_test tests/aax_layout_test.cpp)
    target_link_libraries(aax_layout_test PRIVATE sonore_sdk sonore_aax_library)
    add_test(NAME aax_layout COMMAND aax_layout_test)
    # Its editors, in a window: the native one, and the page.
    foreach(_kind native page)
      add_executable(aax_window_${_kind}_test tests/aax_window_test.cpp)
      target_link_libraries(aax_window_${_kind}_test PRIVATE sonore_sdk sonore_aax_library)
      add_test(NAME aax_window_${_kind} COMMAND aax_window_${_kind}_test)
    endforeach()
    target_compile_definitions(aax_window_page_test PRIVATE SONORE_TEST_PAGE=1)
  endif()

  # The guides' code (sdk/docs/guides), built -- and run where a block says
  # so -- with the tests, so a guide whose code stopped compiling fails here.
  include("${CMAKE_CURRENT_SOURCE_DIR}/tests/doc_snippets.cmake")

  # Not a ctest: it measures, and a timing assertion on shared CI hardware is
  # a flaky test rather than a useful one. Run it by hand, and run it twice
  # (once built -DSONORE_NO_SIMD) to compare both speed AND checksums.
  add_executable(simd_bench tests/simd_bench.cpp)
  target_link_libraries(simd_bench PRIVATE sonore_sdk)

  # What simd_bench left to a person, as a test: the same program built with
  # and without SONORE_NO_SIMD must print the same hash of its float bits.
  add_executable(simd_identity tests/simd_identity.cpp)
  target_link_libraries(simd_identity PRIVATE sonore_sdk)
  add_executable(simd_identity_scalar tests/simd_identity.cpp)
  target_link_libraries(simd_identity_scalar PRIVATE sonore_sdk)
  target_compile_definitions(simd_identity_scalar PRIVATE SONORE_NO_SIMD=1)
  # And on x86-64 a third build with AVX switched on, where Vec8f and Vec4d
  # are one 256-bit register instead of two 128-bit ones: the same hash again.
  set(_simd_wide "")
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64|amd64)$" AND NOT CMAKE_CROSSCOMPILING)
    add_executable(simd_identity_avx tests/simd_identity.cpp)
    target_link_libraries(simd_identity_avx PRIVATE sonore_sdk)
    target_compile_options(simd_identity_avx PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/arch:AVX,-mavx>)
    set(_simd_wide "-DWIDE=$<TARGET_FILE:simd_identity_avx>")
  endif()
  add_test(NAME simd_identity
           COMMAND "${CMAKE_COMMAND}" "-DVECTOR=$<TARGET_FILE:simd_identity>"
                   "-DSCALAR=$<TARGET_FILE:simd_identity_scalar>" ${_simd_wide}
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/simd_identity.cmake")

  # The toolkit in two translation units of one program, which the vendored
  # codecs' C linkage once made fail to link.
  add_executable(two_tu_test tests/two_tu_a.cpp tests/two_tu_b.cpp)
  target_link_libraries(two_tu_test PRIVATE sonore_sdk)
  add_test(NAME two_translation_units COMMAND two_tu_test)
  # The Audio Unit plist, configured with a vendor and name that need
  # escaping, read as XML: no host registers a component whose plist is not.
  add_test(NAME au_plist
           COMMAND "${CMAKE_COMMAND}" "-DSDK=${CMAKE_CURRENT_SOURCE_DIR}"
                   "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/au_plist_check.plist"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_plist_check.cmake")
  # The SDK as a stranger gets it: this build installed into a fresh prefix,
  # and a project that knows only find_package(SonoreSDK) builds a program, a
  # CLAP and a VST3 against it. The installed layout broke three times with
  # every other test green.
  add_test(NAME install_consume
           COMMAND "${CMAKE_COMMAND}" "-DBUILD=${CMAKE_CURRENT_BINARY_DIR}"
                   "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/install_consume" "-DCONFIG=$<CONFIG>"
                   "-DGEN=${CMAKE_GENERATOR}" "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}"
                   "-DTOOLSET=${CMAKE_GENERATOR_TOOLSET}"
                   "-DPLUGIN=${CMAKE_CURRENT_SOURCE_DIR}/examples/trim/plugin.cpp"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/install_consume.cmake")
  set_tests_properties(install_consume PROPERTIES TIMEOUT 1800)
  # cmake/sonore_new_plugin.cmake, run as a new user runs it, and its project
  # built and tested.
  add_test(NAME new_plugin
           COMMAND "${CMAKE_COMMAND}" "-DSDK=${CMAKE_CURRENT_SOURCE_DIR}"
                   "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/new_plugin" "-DCONFIG=$<CONFIG>"
                   "-DGEN=${CMAKE_GENERATOR}" "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}"
                   "-DTOOLSET=${CMAKE_GENERATOR_TOOLSET}"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/new_plugin.cmake")
  set_tests_properties(new_plugin PROPERTIES TIMEOUT 900)
  # sonore_add_ui() on a folder with every kind of name in it.
  add_test(NAME embed_ui
           COMMAND "${CMAKE_COMMAND}" "-DSDK=${CMAKE_CURRENT_SOURCE_DIR}"
                   "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/embed_ui" "-DCONFIG=$<CONFIG>"
                   "-DGEN=${CMAKE_GENERATOR}" "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}"
                   "-DTOOLSET=${CMAKE_GENERATOR_TOOLSET}"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/embed_ui.cmake")
  set_tests_properties(embed_ui PROPERTIES TIMEOUT 300)
  # What the helpers make for Android and for a Mac, read back from here.
  add_test(NAME helper_targets
           COMMAND "${CMAKE_COMMAND}" "-DSDK=${CMAKE_CURRENT_SOURCE_DIR}"
                   "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/helper_targets"
                   "-DGEN=${CMAKE_GENERATOR}" "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}"
                   "-DTOOLSET=${CMAKE_GENERATOR_TOOLSET}"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/helper_targets.cmake")
  set_tests_properties(helper_targets PROPERTIES TIMEOUT 300)
  # Two forms of process() of which only one would be called do not build.
  add_test(NAME process_forms
           COMMAND "${CMAKE_COMMAND}" "-DSDK=${CMAKE_CURRENT_SOURCE_DIR}"
                   "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/process_forms"
                   "-DGEN=${CMAKE_GENERATOR}" "-DPLATFORM=${CMAKE_GENERATOR_PLATFORM}"
                   "-DTOOLSET=${CMAKE_GENERATOR_TOOLSET}"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/process_forms.cmake")
  set_tests_properties(process_forms PROPERTIES TIMEOUT 600)
  # The widgets with RTTI off, which a dynamic_cast once made throw.
  add_executable(no_rtti_test tests/no_rtti_test.cpp)
  target_link_libraries(no_rtti_test PRIVATE sonore_sdk)
  target_compile_options(no_rtti_test PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/GR-,-fno-rtti>)
  add_test(NAME no_rtti COMMAND no_rtti_test)
  # One program per area: these replace operator new to count allocations,
  # start threads and processes, or talk to the OS, so they stay out of
  # sdk_tests. Each prints its checks and fails on any.
  find_package(Threads REQUIRED)
  foreach(_area dsp_maths dsp_options filter_design simd_types fft convolution precision spectrum level_meter midi_osc core_crypto audio_io core_data gui_widgets audio_sources gui_infra system modules opengl metal mac_input javascript app_infra app_windows mac_host standalone_shell)
    add_executable(${_area}_test tests/${_area}_test.cpp)
    target_link_libraries(${_area}_test PRIVATE sonore_sdk Threads::Threads)
    add_test(NAME ${_area} COMMAND ${_area}_test)
  endforeach()
  # A header must not warn in a user's build: what gcc said of these at -Wall
  # -Wextra. The first is new in gcc 12, and says it only when it optimises.
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 12)
    target_compile_options(gui_infra_test PRIVATE -Werror=dangling-pointer)
    target_compile_options(app_infra_test PRIVATE -Werror=ignored-qualifiers)
    target_compile_options(core_data_test PRIVATE -Werror=comment)
  endif()
  if(WIN32)
    # A library that needs another in its folder, for DynamicLibrary: a folder of
    # their own, or the test's would be searched and the second always found.
    foreach(_library SonoreLibraryBeside SonoreLibraryFixture)
      add_library(${_library} SHARED tests/library_fixture.cpp)
      set_target_properties(${_library} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_CURRENT_BINARY_DIR}/fixtures/library>")
    endforeach()
    target_compile_definitions(SonoreLibraryBeside PRIVATE SONORE_FIXTURE_BESIDE=1)
    target_link_libraries(SonoreLibraryFixture PRIVATE SonoreLibraryBeside)
    target_compile_definitions(system_test PRIVATE
      SONORE_TEST_LIBRARY="$<TARGET_FILE:SonoreLibraryFixture>")
    add_dependencies(system_test SonoreLibraryFixture)
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # A libcurl by its own name (libcurl.so.4), in a folder nothing looks in.
    add_library(SonoreCurlFixture SHARED tests/curl_fixture.cpp)
    set_target_properties(SonoreCurlFixture PROPERTIES OUTPUT_NAME curl VERSION 4 SOVERSION 4
      LIBRARY_OUTPUT_DIRECTORY "$<1:${CMAKE_CURRENT_BINARY_DIR}/fixtures/curl>")
    target_compile_definitions(system_test PRIVATE
      SONORE_TEST_CURL="$<TARGET_FILE:SonoreCurlFixture>")
    add_dependencies(system_test SonoreCurlFixture)
    target_link_libraries(system_test PRIVATE ${CMAKE_DL_LIBS})
  endif()
  # dsp_options decodes the audio fixtures from memory against the files.
  target_compile_definitions(dsp_options_test PRIVATE SONORE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  # images reads its fixtures from tests/data; code_editor shares sdk_tests'
  # temp_path.h.
  add_executable(images_test tests/images_test.cpp)
  target_link_libraries(images_test PRIVATE sonore_sdk Threads::Threads)
  target_compile_definitions(images_test PRIVATE SONORE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  add_test(NAME images COMMAND images_test)

  # Every file reader, with each of its allocations failing in turn.
  add_executable(low_memory_test tests/low_memory_test.cpp)
  target_link_libraries(low_memory_test PRIVATE sonore_sdk)
  target_compile_definitions(low_memory_test PRIVATE SONORE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  add_test(NAME low_memory COMMAND low_memory_test)
  add_executable(code_editor_test tests/code_editor_test.cpp)
  target_link_libraries(code_editor_test PRIVATE sonore_sdk Threads::Threads)
  target_include_directories(code_editor_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  add_test(NAME code_editor COMMAND code_editor_test)
  set_tests_properties(opengl PROPERTIES TIMEOUT 300)
  if(UNIX AND NOT APPLE)
    # Mesa's software renderer: the same picture on every machine, and a test
    # run leaves whatever GPU there is alone.
    set_tests_properties(opengl PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")
  endif()
  if(UNIX AND NOT APPLE)
    target_link_libraries(opengl_test PRIVATE dl)
    find_package(X11)
    if(X11_FOUND) # without it the GL half is skipped
      target_link_libraries(opengl_test PRIVATE ${X11_X11_LIB})
      target_include_directories(opengl_test PRIVATE ${X11_X11_INCLUDE_PATH})
      target_compile_definitions(opengl_test PRIVATE TEST_LINKS_X11=1)
      # Two plugins' worth of it, each with statics of its own and unloadable.
      foreach(_module A B)
        add_library(SonoreGlModule${_module} MODULE tests/gl_module_fixture.cpp)
        target_link_libraries(SonoreGlModule${_module} PRIVATE sonore_sdk ${CMAKE_DL_LIBS})
        target_include_directories(SonoreGlModule${_module} PRIVATE ${X11_X11_INCLUDE_PATH})
        set_target_properties(SonoreGlModule${_module} PROPERTIES PREFIX ""
          CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
          LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
        _sonore_plugin_exports(SonoreGlModule${_module} gl_module_open gl_module_close)
        target_compile_definitions(opengl_test PRIVATE
          SONORE_TEST_GL_MODULE_${_module}="$<TARGET_FILE:SonoreGlModule${_module}>")
        add_dependencies(opengl_test SonoreGlModule${_module})
      endforeach()
    endif()
  endif()
  # Box2DRenderer against a Box2D the user points at: nothing is vendored.
  set(SONORE_BOX2D_DIR "" CACHE PATH "A Box2D source tree (3.1+ or 2.4) for box2d_renderer_test")
  if(SONORE_BOX2D_DIR)
    if(EXISTS "${SONORE_BOX2D_DIR}/include/box2d/id.h")
      enable_language(C)
      file(GLOB _b2 "${SONORE_BOX2D_DIR}/src/*.c")
    else()
      file(GLOB_RECURSE _b2 "${SONORE_BOX2D_DIR}/src/*.cpp")
    endif()
    add_library(sonore_box2d STATIC ${_b2})
    set_target_properties(sonore_box2d PROPERTIES C_STANDARD 17)
    target_include_directories(sonore_box2d PUBLIC "${SONORE_BOX2D_DIR}/include" PRIVATE "${SONORE_BOX2D_DIR}/src")
    add_executable(box2d_renderer_test tests/box2d_renderer_test.cpp)
    target_link_libraries(box2d_renderer_test PRIVATE sonore_sdk sonore_box2d)
    add_test(NAME box2d_renderer COMMAND box2d_renderer_test)
  endif()
  if(APPLE)
    # DynamicFft on vDSP (SONORE_FFT_ACCELERATE): the same suite, held to the
    # DFT's definition instead of the portable transform's bits.
    add_executable(fft_accelerate_test tests/fft_test.cpp)
    target_link_libraries(fft_accelerate_test PRIVATE sonore_sdk Threads::Threads "-framework Accelerate")
    target_compile_definitions(fft_accelerate_test PRIVATE SONORE_FFT_ACCELERATE=1)
    add_test(NAME fft_accelerate COMMAND fft_accelerate_test)
    target_link_libraries(mac_host_test PRIVATE "-framework AppKit" objc)
    # Run on a Mac, in a GUI session: what the AU host, the workgroups, the
    # accessibility bridge and the input methods find there. Never run here.
    # MIDI in and out through the Mac's own server, between ports of its own.
    add_executable(core_midi_test tests/core_midi_test.cpp)
    target_link_libraries(core_midi_test PRIVATE sonore_sdk "-framework CoreMIDI" "-framework CoreAudio"
                          "-framework AudioToolbox" "-framework CoreFoundation")
    add_test(NAME core_midi COMMAND core_midi_test)
    add_executable(mac_host_selftest tests/mac_host_selftest.cpp)
    target_link_libraries(mac_host_selftest PRIVATE sonore_sdk "-framework AudioToolbox"
                          "-framework CoreAudio" "-framework CoreFoundation" "-framework AppKit" objc)
    add_test(NAME mac_host_selftest COMMAND mac_host_selftest)
    add_executable(mac_input_selftest tests/mac_input_selftest.cpp)
    target_link_libraries(mac_input_selftest PRIVATE sonore_sdk)
    add_test(NAME mac_input_selftest COMMAND mac_input_selftest)
    # What a page's folder serves and which keys get past the page, in the
    # system's own WebKit.
    if(SONORE_GUI)
      add_executable(webview_mac_selftest tests/webview_mac_selftest.mm)
      target_link_libraries(webview_mac_selftest PRIVATE sonore_sdk)
      target_compile_options(webview_mac_selftest PRIVATE -fno-objc-arc)
      add_test(NAME webview_mac_selftest COMMAND webview_mac_selftest)
      set_tests_properties(webview_mac_selftest PROPERTIES TIMEOUT 900)
    endif()
  elseif(UNIX)
    target_link_libraries(mac_host_test PRIVATE dl)
  endif()
  # plugin_state loads a LADSPA gain built here, through the host it tests.
  add_library(ladspa_gain_plugin MODULE tests/ladspa_gain_plugin.cpp)
  # This and the raw-API fixtures further down link nothing of the SDK's, so
  # they do not get sonore_sdk's C++17, and AppleClang's default is C++98: the
  # first macOS build stopped at the first constexpr. Each asks for it itself.
  target_compile_features(ladspa_gain_plugin PRIVATE cxx_std_17)
  target_include_directories(ladspa_gain_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include" "${SONORE_SDK_DIR}/third_party/clap/include")
  add_executable(plugin_state_test tests/plugin_state_test.cpp)
  target_link_libraries(plugin_state_test PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME plugin_state COMMAND plugin_state_test $<TARGET_FILE:ladspa_gain_plugin>)
  if(UNIX AND NOT APPLE)
    target_link_libraries(plugin_state_test PRIVATE dl)
  endif()
  # One header first and the rest after it, an order at a time: building is the test.
  foreach(order RANGE 1 5)
    add_library(sonore_include_order_${order} OBJECT tests/include_order.cpp)
    target_link_libraries(sonore_include_order_${order} PRIVATE sonore_sdk)
    target_compile_definitions(sonore_include_order_${order} PRIVATE SONORE_INCLUDE_ORDER=${order})
  endforeach()
  # And every public header, a plugin's in three formats and the application's
  # among them, after the five words Qt's headers define as macros. Not those of
  # one system or one build alone, which formats.h includes where they belong.
  file(GLOB _headers RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/include" CONFIGURE_DEPENDS
       include/sonore/*.h include/sonore/gfx/*.h)
  list(FILTER _headers EXCLUDE REGEX "_wrapper[.]h|/(au_view|wasm_abi|window_win32|standalone(_android|_ios)?)[.]h")
  list(TRANSFORM _headers REPLACE "(.+)" "#include <\\1>")
  string(JOIN "\n" _headers ${_headers})
  file(CONFIGURE OUTPUT qt_keywords/every_header.h CONTENT "${_headers}\n" @ONLY)
  add_library(sonore_qt_keywords OBJECT tests/qt_keywords.cpp)
  target_link_libraries(sonore_qt_keywords PRIVATE sonore_sdk)
  target_compile_definitions(sonore_qt_keywords PRIVATE
    SONORE_BUILD_VST3=1 SONORE_BUILD_LV2=1 SONORE_BUILD_STANDALONE=1)
  target_include_directories(sonore_qt_keywords PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/qt_keywords"
    "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
  # And a plugin that includes none of the toolkit.
  add_library(sonore_audio_only_plugin OBJECT tests/audio_only_plugin.cpp)
  target_link_libraries(sonore_audio_only_plugin PRIVATE sonore_sdk)
  if(WIN32)
    # windows.h first, min and max left as macros, then the SDK.
    add_executable(windows_minmax_test tests/windows_minmax_test.cpp)
    target_link_libraries(windows_minmax_test PRIVATE sonore_sdk)
    add_test(NAME windows_minmax COMMAND windows_minmax_test)
    # And at /W4 /WX, because it is the one translation unit that holds many
    # of the headers at once. The examples' objects below reach only what they
    # include, and two headers can clash only together: crypto.h's Blowfish
    # table, a local kPi, hid audio.h's sonore::kPi (C4459), and a project at
    # /W4 /WX that included both did not compile.
    if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
      target_compile_options(windows_minmax_test PRIVATE /W4 /WX)
    endif()
  endif()
  if(MSVC)
    # The macOS build of a plugin (every format, the Cocoa editor, au_view.h)
    # and of the standalone, compiled here on every build, for a change to be
    # caught before macOS CI sees it: the headers that choose a platform take
    # _WIN32 first, so nothing else here reads their Mac halves. __APPLE__
    # defined, _WIN32 undefined, Apple's declarations from tests/au_shim.
    # Compile-only; see tests/mac_syntax_plugin.cpp for what it does and does
    # not prove.
    # One target each: both define the plugin's exports, and a library made
    # of the two objects warned of the duplicates (LNK4006).
    foreach(_mac plugin standalone audio_io modules opengl app_infra app_windows mac_input mac_host showcase player auv3 auv3_host)
      add_library(sonore_mac_syntax_${_mac} OBJECT tests/mac_syntax_${_mac}.cpp)
      target_compile_features(sonore_mac_syntax_${_mac} PRIVATE cxx_std_17)
      target_include_directories(sonore_mac_syntax_${_mac} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include" "${SONORE_SDK_DIR}/third_party/clap/include"
        "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim" "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/win"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/msvc")
      target_compile_definitions(sonore_mac_syntax_${_mac} PRIVATE __APPLE__=1
        SONORE_APPLE_SYNTAX_CHECK=1 _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
      # /bigobj: these link nothing, so they do not get sonore_sdk's, and a
      # Debug build of the plugin, the standalone and the showcase passes
      # 65,279 sections (C1128 on CI's Windows-Debug job).
      target_compile_options(sonore_mac_syntax_${_mac} PRIVATE /U_WIN32 /W4 /bigobj
        "/FI${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/msvc/posix_compat.h")
    endforeach()
    # The same, read as iOS (SONORE_IOS_SYNTAX_CHECK): the AUv3 with its
    # UIKit editor peer, and the standalone as an iPhone app -- RemoteIO,
    # the audio session, the app delegate. Against the same shim, so with the
    # same limits: the iOS SDK itself is read by CI's iOS job.
    foreach(_ios auv3 standalone)
      add_library(sonore_ios_syntax_${_ios} OBJECT tests/mac_syntax_${_ios}.cpp)
      target_compile_features(sonore_ios_syntax_${_ios} PRIVATE cxx_std_17)
      target_include_directories(sonore_ios_syntax_${_ios} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include" "${SONORE_SDK_DIR}/third_party/clap/include"
        "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim" "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/win"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/msvc")
      target_compile_definitions(sonore_ios_syntax_${_ios} PRIVATE __APPLE__=1
        SONORE_APPLE_SYNTAX_CHECK=1 SONORE_IOS_SYNTAX_CHECK=1 _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
      target_compile_options(sonore_ios_syntax_${_ios} PRIVATE /U_WIN32 /W4 /bigobj
        "/FI${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/msvc/posix_compat.h")
    endforeach()
    # The system layer's POSIX halves (sockets, spawn, mmap), read as macOS.
    add_library(sonore_system_syntax OBJECT tests/system_syntax.cpp)
    target_compile_features(sonore_system_syntax PRIVATE cxx_std_17)
    target_include_directories(sonore_system_syntax PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/win" "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/msvc")
    target_compile_definitions(sonore_system_syntax PRIVATE __APPLE__=1
      SONORE_APPLE_SYNTAX_CHECK=1 _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE)
    target_compile_options(sonore_system_syntax PRIVATE /U_WIN32 /W4
      "/FI${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim/msvc/posix_compat.h")
  endif()

  add_executable(sonore_sdk_tests tests/sdk_tests.cpp)
  target_link_libraries(sonore_sdk_tests PRIVATE sonore_sdk)
  # thread_pool.h uses std::thread, which on glibc needs pthread at LINK time
  # even though the header compiles without it. MSVC needs nothing.
  find_package(Threads REQUIRED)
  target_link_libraries(sonore_sdk_tests PRIVATE Threads::Threads)
  target_compile_definitions(sonore_sdk_tests
    PRIVATE SONORE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
            SONORE_TEST_PROJECT_VERSION="${PROJECT_VERSION}")
  target_include_directories(sonore_sdk_tests PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  if(APPLE)
    # The MIDI-output tests reach CoreMIDI (MIDIClientCreate and friends), and
    # the file dialog reaches AppKit through the Objective-C runtime. Neither
    # is dlopened the way the Linux backends are, so both must be LINKED.
    target_link_libraries(sonore_sdk_tests PRIVATE
      "-framework CoreMIDI" "-framework CoreFoundation" "-framework AppKit" objc)
  endif()
  add_test(NAME sdk_tests COMMAND sonore_sdk_tests)

  # ── Windows on Arm, parsed ─────────────────────────────────────────────────
  # No ARM64 CRT is installed on the box that develops this, so nothing here
  # can LINK for Windows on Arm -- and the denormal guard shipped GNU inline
  # assembly under _M_ARM64, which cl.exe rejects outright, for as long as
  # nothing compiled for that target. clang-cl parses for any architecture it
  # was built with, so whenever it IS the compiler (the build farm's, and the
  # Windows-clangcl CI job) every translation unit that reaches a
  # platform-specific line is parsed for aarch64-pc-windows-msvc as a test.
  # See tests/arm64_syntax.cmake for what that proves and what it cannot.
  if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang"
     AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "[Aa][Rr][Mm]64")
    # The paths themselves, not the target's INTERFACE_INCLUDE_DIRECTORIES:
    # that property carries $<BUILD_INTERFACE:>/$<INSTALL_INTERFACE:> since the
    # SDK became installable, and add_test evaluates the install half to an
    # EMPTY list element -- a bare "/I" that clang-cl then feeds the NEXT
    # argument (the WebView2 include) as its directory. WebView2.h not found.
    set(_arm64_inc "${CMAKE_CURRENT_SOURCE_DIR}/include"
                   "${CMAKE_CURRENT_SOURCE_DIR}/third_party/clap/include")
    set(_arm64_defs "_CRT_SECURE_NO_WARNINGS")
    if(TARGET sonore_webview2)
      get_target_property(_wv2_inc sonore_webview2 INTERFACE_INCLUDE_DIRECTORIES)
      list(APPEND _arm64_inc ${_wv2_inc})
      list(APPEND _arm64_defs "SONORE_HAS_WEBVIEW2=1")
    endif()
    add_test(NAME windows_arm64_syntax
      COMMAND "${CMAKE_COMMAND}" "-DCXX=${CMAKE_CXX_COMPILER}"
              "-DSDK=${CMAKE_CURRENT_SOURCE_DIR}" "-DINCLUDES=${_arm64_inc}"
              "-DDEFS=${_arm64_defs}"
              -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/arm64_syntax.cmake")
  endif()

  # Every parser that reads bytes it did not write, under mutation. The quick
  # pass here is seconds; scripts/sdk-sanitize.mjs runs the same binary at
  # depth under ASan+UBSan, which is where it found what it has found.
  add_executable(fuzz_parsers tests/fuzz_parsers.cpp)
  target_link_libraries(fuzz_parsers PRIVATE sonore_sdk)
  target_compile_definitions(fuzz_parsers
    PRIVATE SONORE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  target_include_directories(fuzz_parsers PRIVATE
    "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(UNIX AND NOT APPLE)
    target_link_libraries(fuzz_parsers PRIVATE dl Threads::Threads)
  endif()
  # Every fuzzer runs a shorter walk in Debug, where it is twenty times
  # slower: the Debug suite is there for what only a debug build checks --
  # the STL's iterator checks, asserts -- not for depth. A fuzzer that hangs
  # fails at ten minutes (SONORE_FUZZ_TESTS below), not ctest's default
  # twenty-five.
  add_test(NAME fuzz_parsers COMMAND fuzz_parsers --iterations $<IF:$<CONFIG:Debug>,30,120>)
  # The state loader every format shares, fed damaged sessions through CLAP's
  # state extension with the ducker compiled in.
  add_executable(fuzz_state tests/fuzz_state.cpp)
  target_link_libraries(fuzz_state PRIVATE sonore_sdk)
  # As every test with a plugin compiled in: the wrapper's backends dlopen and
  # its handovers start threads, and glibc before 2.34 keeps both apart.
  if(UNIX AND NOT APPLE)
    target_link_libraries(fuzz_state PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME fuzz_state COMMAND fuzz_state)
  # Every order of calls the CLAP specification allows, walked at random --
  # rates, block sizes down to zero, resets, flushes and state loads at any
  # point -- against the examples that between them have notes, a sidechain,
  # aux outputs, MIDI out (arp), sample voices (sampler), a channel count the
  # host picks (trim) and a convolver's latency (reverb). Only the first
  # three were walked here; the rest were walked by hand, and a regression in
  # what only they do would have shipped.
  foreach(fx synth ducker splitter arp sampler trim reverb)
    add_executable(fuzz_calls_${fx} tests/fuzz_calls.cpp)
    target_link_libraries(fuzz_calls_${fx} PRIVATE sonore_sdk)
    target_compile_definitions(fuzz_calls_${fx} PRIVATE
      SONORE_FUZZ_PLUGIN="${CMAKE_CURRENT_SOURCE_DIR}/examples/${fx}/plugin.cpp")
    if(UNIX AND NOT APPLE)
      target_link_libraries(fuzz_calls_${fx} PRIVATE dl Threads::Threads)
    endif()
    add_test(NAME fuzz_calls_${fx} COMMAND fuzz_calls_${fx} --steps $<IF:$<CONFIG:Debug>,2000,20000>)
  endforeach()
  # Every processor handed one sample that is not audio -- NaN, either
  # infinity, and 1e38 -- and one setting that is not a number, against an
  # unspoilt twin a second later; and a reset that leaves nothing behind. In
  # parts because a fuzz pedal solved four times a sample is not quick, and
  # ctest -j is.
  add_executable(bad_audio_test tests/bad_audio_test.cpp)
  target_link_libraries(bad_audio_test PRIVATE sonore_sdk)
  foreach(_part 0 1 2 3)
    add_test(NAME bad_audio_${_part} COMMAND bad_audio_test ${_part} 4)
  endforeach()
  # The README's plugin, cut out of README.md: the first C++ block. It is what
  # people copy, so it is built and listened to like the examples. (The
  # guides' blocks are tests/doc_snippets.cmake's; the README is not a guide,
  # and its block is checked for what it does, not only that it compiles.)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS README.md)
  file(READ README.md _readme)
  string(FIND "${_readme}" "```cpp" _begin)
  math(EXPR _begin "${_begin} + 6")
  string(SUBSTRING "${_readme}" ${_begin} -1 _readme)
  string(FIND "${_readme}" "```" _length)
  string(SUBSTRING "${_readme}" 0 ${_length} _readme)
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/readme/readme_example.cpp" CONTENT "${_readme}")
  add_executable(readme_example_test tests/readme_example_test.cpp)
  target_include_directories(readme_example_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/readme")
  target_link_libraries(readme_example_test PRIVATE sonore_sdk)
  if(UNIX AND NOT APPLE)
    target_link_libraries(readme_example_test PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME readme_example COMMAND readme_example_test)
  # The native generic editor under random hands: mouse, wheel, keys and
  # resizes through the MouseRouter a window uses, every kind of row.
  add_executable(fuzz_ui tests/fuzz_ui.cpp)
  target_link_libraries(fuzz_ui PRIVATE sonore_sdk)
  add_test(NAME fuzz_ui COMMAND fuzz_ui --steps $<IF:$<CONFIG:Debug>,1500,10000>)
  # ...and the rest of the toolkit: text fields, lists, tables, a tree, tabs,
  # a viewport, collapsible sections, range sliders and a keyboard together.
  add_executable(fuzz_widgets tests/fuzz_widgets.cpp)
  target_link_libraries(fuzz_widgets PRIVATE sonore_sdk)
  # 2000 at least: it requires the events to have reached eight of its ten
  # kinds of callback, and 800 sometimes do not.
  add_test(NAME fuzz_widgets COMMAND fuzz_widgets --steps $<IF:$<CONFIG:Debug>,2000,4000>)
  # The drawing API fed what paint code computes when it goes wrong -- NaN,
  # infinities, 1e30, zero and negative sizes -- through every call, with a
  # watchdog for a call that never returns. Seconds here; the default 20000
  # frames, and scripts/sdk-sanitize.mjs, go deeper.
  add_executable(fuzz_graphics tests/fuzz_graphics.cpp)
  target_link_libraries(fuzz_graphics PRIVATE sonore_sdk)
  if(UNIX AND NOT APPLE)
    target_link_libraries(fuzz_graphics PRIVATE Threads::Threads)
  endif()
  add_test(NAME fuzz_graphics COMMAND fuzz_graphics --steps $<IF:$<CONFIG:Debug>,300,1500>)

  # Area fuzzers: random input through each area's parsers and widgets.
  add_executable(fuzz_midi_osc tests/fuzz_midi_osc.cpp)
  target_link_libraries(fuzz_midi_osc PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_midi_osc COMMAND fuzz_midi_osc --cases $<IF:$<CONFIG:Debug>,4000,24000>)
  add_executable(fuzz_core_crypto tests/fuzz_core_crypto.cpp)
  target_link_libraries(fuzz_core_crypto PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_core_crypto COMMAND fuzz_core_crypto --iterations $<IF:$<CONFIG:Debug>,300,1500>)
  add_executable(fuzz_audio_io tests/fuzz_audio_io.cpp)
  target_link_libraries(fuzz_audio_io PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_audio_io COMMAND fuzz_audio_io)
  add_executable(fuzz_core_data tests/fuzz_core_data.cpp)
  target_link_libraries(fuzz_core_data PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_core_data COMMAND fuzz_core_data)
  add_executable(fuzz_plugin_state tests/fuzz_plugin_state.cpp)
  target_link_libraries(fuzz_plugin_state PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_plugin_state COMMAND fuzz_plugin_state)
  if(UNIX AND NOT APPLE)
    target_link_libraries(fuzz_plugin_state PRIVATE dl)
  endif()
  # User preset files from a folder anybody can write to: the container, the
  # header-only listing reader, imports (.vstpreset too), loads into a probe
  # plugin, and the file-name rules on arbitrary bytes.
  add_executable(fuzz_user_presets tests/fuzz_user_presets.cpp)
  target_link_libraries(fuzz_user_presets PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_user_presets COMMAND fuzz_user_presets)
  if(UNIX AND NOT APPLE)
    target_link_libraries(fuzz_user_presets PRIVATE dl)
  endif()
  # Every widget, pressed and dragged and typed at while the plugin changes it,
  # and the window as it was drawn a piece at a time held to all of it drawn anew.
  add_executable(widget_monkey_test tests/widget_monkey_test.cpp)
  target_link_libraries(widget_monkey_test PRIVATE sonore_sdk Threads::Threads)
  foreach(_seed 1 2)
    add_test(NAME widget_monkey_${_seed} COMMAND widget_monkey_test ${_seed} $<IF:$<CONFIG:Debug>,5000,30000>)
  endforeach()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The sound card and the MIDI port, against stand-ins for the two libraries
    # the SDK dlopens: what a real one cannot be asked for on demand.
    foreach(_lib jack:0 asound:2)
      string(REPLACE ":" ";" _lib "${_lib}")
      list(GET _lib 0 _name)
      list(GET _lib 1 _version)
      add_library(fake_${_name} SHARED tests/linux_audio_fakes.cpp)
      target_compile_features(fake_${_name} PRIVATE cxx_std_17)
      set_target_properties(fake_${_name} PROPERTIES OUTPUT_NAME ${_name} SOVERSION ${_version}
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fakes")
    endforeach()
    add_executable(linux_audio_test tests/linux_audio_test.cpp)
    target_link_libraries(linux_audio_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
    add_dependencies(linux_audio_test fake_jack fake_asound)
    add_test(NAME linux_audio COMMAND linux_audio_test)
    # And the standalone, on a machine whose sound card comes and goes.
    add_executable(standalone_device_test tests/standalone_device_test.cpp)
    target_link_libraries(standalone_device_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
    add_dependencies(standalone_device_test fake_jack fake_asound)
    add_test(NAME standalone_device COMMAND standalone_device_test)
    set_tests_properties(linux_audio standalone_device PROPERTIES
      ENVIRONMENT "LD_LIBRARY_PATH=${CMAKE_CURRENT_BINARY_DIR}/fakes")

    # Android's MIDI input, over stand-ins for Java and libamidi.
    add_executable(android_midi_test tests/android_midi_test.cpp)
    target_link_libraries(android_midi_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
    target_include_directories(android_midi_test PRIVATE tests/android_shim)
    add_test(NAME android_midi COMMAND android_midi_test)
    # And the app an APK is, through its activity's life, over the same.
    add_executable(android_app_test tests/android_app_test.cpp)
    target_link_libraries(android_app_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
    target_include_directories(android_app_test PRIVATE tests/android_shim)
    add_test(NAME android_app COMMAND android_app_test)

    # Two iOS editors in one process, on a runtime of the test's own: the UIKit
    # window as the iOS syntax checks read it, and run. And the standalone app,
    # taken through UIKit's life cycle.
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND CMAKE_SIZEOF_VOID_P EQUAL 8)
      add_executable(uikit_window_test tests/uikit_window_test.cpp)
      target_link_libraries(uikit_window_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
      target_include_directories(uikit_window_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests/au_shim")
      target_compile_options(uikit_window_test PRIVATE -U__linux__)
      target_compile_definitions(uikit_window_test PRIVATE __APPLE__=1
        SONORE_APPLE_SYNTAX_CHECK=1 SONORE_IOS_SYNTAX_CHECK=1
        SONORE_TEST_IOS_PLIST="${CMAKE_CURRENT_SOURCE_DIR}/cmake/iOS-App-Info.plist.in")
      # The window looks CoreGraphics up in the program by name.
      set_target_properties(uikit_window_test PROPERTIES ENABLE_EXPORTS ON)
      add_test(NAME uikit_window COMMAND uikit_window_test)
    endif()

    # A plugin's window in a host's, on a real display server: they skip where
    # there is none. X11 is linked by the tests, which are the host; the SDK
    # opens it by itself.
    find_package(X11)
    if(X11_FOUND)
      foreach(_test clap_x11_editor clap_editor_clock vst3_x11_editor host_x11_editor lv2_x11_ui xembed x11_window desktop_window_x11)
        add_executable(${_test}_test tests/${_test}_test.cpp)
        target_link_libraries(${_test}_test PRIVATE sonore_sdk ${X11_X11_LIB} ${CMAKE_DL_LIBS})
        target_include_directories(${_test}_test PRIVATE ${X11_X11_INCLUDE_PATH}
          "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
      endforeach()
      add_test(NAME clap_editor_clock COMMAND clap_editor_clock_test)
      add_test(NAME clap_x11_editor COMMAND clap_x11_editor_test $<TARGET_FILE:SonoreSynth>)
      add_test(NAME vst3_x11_editor COMMAND vst3_x11_editor_test $<TARGET_FILE:SonoreSynthVST3>)
      add_test(NAME lv2_x11_ui COMMAND lv2_x11_ui_test
               "$<TARGET_FILE_DIR:SonoreSynthLV2>/SonoreSynthLV2.lv2" $<TARGET_FILE:SonoreSynthLV2>
               --expect-keys)
      add_test(NAME host_x11_editor COMMAND host_x11_editor_test $<TARGET_FILE_DIR:SonoreSynth>)
      add_test(NAME xembed COMMAND xembed_test)
      add_test(NAME x11_window COMMAND x11_window_test)
      add_test(NAME desktop_window_x11 COMMAND desktop_window_x11_test)
    endif()
  endif()
  add_executable(fuzz_gui_widgets tests/fuzz_gui_widgets.cpp)
  target_link_libraries(fuzz_gui_widgets PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_gui_widgets COMMAND fuzz_gui_widgets --steps $<IF:$<CONFIG:Debug>,2000,4000>)
  add_executable(fuzz_images tests/fuzz_images.cpp)
  target_link_libraries(fuzz_images PRIVATE sonore_sdk Threads::Threads)
  target_compile_definitions(fuzz_images PRIVATE SONORE_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  add_test(NAME fuzz_images COMMAND fuzz_images --iterations $<IF:$<CONFIG:Debug>,20,60>)
  add_executable(fuzz_gui_infra tests/fuzz_gui_infra.cpp)
  target_link_libraries(fuzz_gui_infra PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_gui_infra COMMAND fuzz_gui_infra 20000)
  add_executable(fuzz_code_editor tests/fuzz_code_editor.cpp)
  target_link_libraries(fuzz_code_editor PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_code_editor COMMAND fuzz_code_editor --steps 20000 --seed 1)
  add_executable(fuzz_system tests/fuzz_system.cpp)
  target_link_libraries(fuzz_system PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_system COMMAND fuzz_system)
  add_executable(fuzz_modules tests/fuzz_modules.cpp)
  target_link_libraries(fuzz_modules PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_modules COMMAND fuzz_modules)
  add_executable(fuzz_javascript tests/fuzz_javascript.cpp)
  target_link_libraries(fuzz_javascript PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_javascript COMMAND fuzz_javascript)
  add_executable(fuzz_app_infra tests/fuzz_app_infra.cpp)
  target_link_libraries(fuzz_app_infra PRIVATE sonore_sdk Threads::Threads)
  add_test(NAME fuzz_app_infra COMMAND fuzz_app_infra --iterations $<IF:$<CONFIG:Debug>,3000,20000>)

  # The wasm ABI's pooled instances, compiled natively: two handles in one
  # module, each with its own MIDI inlet and key, rendered out of order.
  add_executable(wasm_pool_test tests/wasm_pool_test.cpp)
  target_link_libraries(wasm_pool_test PRIVATE sonore_sdk)
  add_test(NAME wasm_pool COMMAND wasm_pool_test)

  # The sampler example's sample handover, with a loading thread and a
  # rendering thread running against each other. Compiles the example's DSP
  # into the test (SONORE_EXAMPLE_DSP_ONLY), the way rt_safety_test does.
  add_executable(sampler_stress tests/sampler_stress_test.cpp)
  target_link_libraries(sampler_stress PRIVATE sonore_sdk)
  if(UNIX AND NOT APPLE)
    target_link_libraries(sampler_stress PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME sampler_handover COMMAND sampler_stress 3)

  # The reverb example's impulse handover, the same way: state loads on one
  # thread while another renders.
  add_executable(reverb_stress tests/reverb_stress_test.cpp)
  target_link_libraries(reverb_stress PRIVATE sonore_sdk)
  if(UNIX AND NOT APPLE)
    target_link_libraries(reverb_stress PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME reverb_handover COMMAND reverb_stress 3)

  # The two threads a plugin lives on, against each other: state loads,
  # preset loads, parameter reads, render-mode flips and interface edits on
  # the main thread while process() runs. The saturator is compiled INTO the
  # test, like rt_safety_test, so nothing hides behind a module boundary.
  # Three seconds here; scripts/sdk-sanitize.mjs runs it under TSan and ASan.
  # (One source: the test includes the example's plugin.cpp.)
  add_executable(concurrency_test tests/concurrency_test.cpp)
  target_link_libraries(concurrency_test PRIVATE sonore_sdk)
  if(UNIX AND NOT APPLE)
    target_link_libraries(concurrency_test PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME concurrency_clap COMMAND concurrency_test 3)
  # A state loaded on the main thread while audio runs reaches a block whole
  # or not at all. One second, two threads.
  add_executable(state_race_test tests/state_race_test.cpp)
  target_link_libraries(state_race_test PRIVATE sonore_sdk)
  if(UNIX AND NOT APPLE)
    target_link_libraries(state_race_test PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME state_race COMMAND state_race_test 1)

  # Dependency-free licence verification: proves sonore/license.h accepts what
  # Sonorie server signs (fixed vectors minted by the server's own code) and
  # rejects wrong email/product/machine/expired. If it fails, the plugin and the
  # server have drifted and licensed plugins would reject valid keys.
  add_executable(license_test tests/license_test.cpp)
  target_link_libraries(license_test PRIVATE sonore_sdk Threads::Threads) # eight at once
  add_test(NAME license COMMAND license_test)

  # Loads a BUILT .clap the way a DAW does, so what is tested is the shipped
  # artifact rather than a second build of the same source.
  add_executable(clap_host_test tests/clap_host_test.cpp)
  target_link_libraries(clap_host_test PRIVATE sonore_sdk)
  if(UNIX AND NOT APPLE)
    target_link_libraries(clap_host_test PRIVATE dl)
  endif()
  add_test(NAME clap_effect COMMAND clap_host_test $<TARGET_FILE:SonoreSaturator>
           --expect-web-editor)
  add_test(NAME clap_instrument COMMAND clap_host_test $<TARGET_FILE:SonoreSynth>
           --expect-native-editor --expect-poly-mod --expect-sample-accurate
           --expect-mod-matrix)
  add_test(NAME clap_sidechain COMMAND clap_host_test $<TARGET_FILE:SonoreDucker>
                                       --expect-sidechain)
  add_test(NAME clap_channels COMMAND clap_host_test $<TARGET_FILE:SonoreTrim>
                                      --expect-channels 1 8)
  add_test(NAME clap_aux_outs COMMAND clap_host_test $<TARGET_FILE:SonoreSplitter>
                                      --expect-aux-outs 2 --expect-linked-stereo)
  add_test(NAME clap_midi_out COMMAND clap_host_test $<TARGET_FILE:SonoreArp>
                                      --expect-midi-out)
  add_test(NAME clap_sampler COMMAND clap_host_test $<TARGET_FILE:SonoreSampler>)
  add_test(NAME clap_reverb COMMAND clap_host_test $<TARGET_FILE:SonoreReverb>)
  # The showcase's own editor, opened by a host in a real window: the native
  # editor with a plugin's content in it rather than the generic one.
  add_test(NAME clap_showcase COMMAND clap_host_test $<TARGET_FILE:SonoreShowcase> --expect-native-editor)
  # A 64-bit DSP that emits MIDI and moves its latency, tail and state -- the
  # four things the double-precision path used to skip, and no example both
  # speaks doubles and does.
  sonore_add_clap(SonoreDoubleFixture SOURCES tests/double_fixture.cpp)
  add_test(NAME clap_64bit_parity COMMAND clap_host_test $<TARGET_FILE:SonoreDoubleFixture>
                                          --expect-midi-out --expect-64bit-parity)

  # ── Hosting ────────────────────────────────────────────────────────────────
  # sonore/host.h pointed at our own build output: it scans, loads, drives and
  # round-trips state on every .clap the build produced.
  add_executable(host_test tests/host_test.cpp)
  target_link_libraries(host_test PRIVATE sonore_sdk)
  target_include_directories(host_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  # The VST3 half of host.h compiles only where Steinberg's C API is reachable.
  target_include_directories(host_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vst3)
  # The folder that CONTAINS the plugins, which is NOT TARGET_FILE_DIR on
  # macOS: a .clap there is a BUNDLE, so that expression points INSIDE it
  # (X.clap/Contents/MacOS) and the scan sees one bare binary and no plugins
  # at all. It worked on Windows and Linux because a .clap is a plain file
  # there -- and those were the only platforms that ever ran these tests.
  if(CMAKE_CONFIGURATION_TYPES)
    set(SONORE_PLUGIN_DIR "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
  else()
    set(SONORE_PLUGIN_DIR "${CMAKE_CURRENT_BINARY_DIR}")
  endif()
  add_test(NAME hosting COMMAND host_test "${SONORE_PLUGIN_DIR}")
  # A preset root of its own: the CLAP build's presets are files now, the
  # user's folder among them, and a developer's own presets must not change
  # the lists three formats are compared on.
  set_tests_properties(hosting PROPERTIES ENVIRONMENT
                       "SONORE_PRESET_ROOT=${CMAKE_CURRENT_BINARY_DIR}/test-presets")
  # Two instances of every plugin built here, set differently and run
  # interleaved as two tracks are, each against itself alone: a static shared
  # between instances is one track's sound leaking into another's.
  add_executable(instances_test tests/instances_test.cpp)
  target_link_libraries(instances_test PRIVATE sonore_sdk)
  sonore_enable_hosting(instances_test)
  add_test(NAME instances COMMAND instances_test "${SONORE_PLUGIN_DIR}")
  # A song is the same sound in any block size, in either format, played again
  # from the top and out of a saved project, and as loud at every sample rate.
  add_executable(same_sound_test tests/same_sound_test.cpp)
  target_link_libraries(same_sound_test PRIVATE sonore_sdk)
  sonore_enable_hosting(same_sound_test)
  foreach(_plugin Saturator Ducker Splitter Reverb Trim Synth Sampler Arp Showcase)
    add_test(NAME same_sound_${_plugin} COMMAND same_sound_test
             "${SONORE_PLUGIN_DIR}/Sonore${_plugin}.clap"
             "${SONORE_PLUGIN_DIR}/Sonore${_plugin}VST3.vst3")
  endforeach()
  # Projects saved by the plugins of an earlier release, as that release wrote
  # them, open here on the same values.
  add_executable(saved_sessions_test tests/saved_sessions_test.cpp)
  target_link_libraries(saved_sessions_test PRIVATE sonore_sdk)
  sonore_enable_hosting(saved_sessions_test)
  add_test(NAME saved_sessions COMMAND saved_sessions_test "${SONORE_PLUGIN_DIR}"
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/sessions/sdk_1_0_0.txt")
  # Every plugin built here, in every format, walked at random through every
  # order of calls the host allows: prepare and release at any rate, block
  # size and width, blocks with MIDI, resets, parameters, state, restarts.
  add_executable(fuzz_hosted tests/fuzz_hosted.cpp)
  target_link_libraries(fuzz_hosted PRIVATE sonore_sdk)
  sonore_enable_hosting(fuzz_hosted)
  add_test(NAME fuzz_hosted COMMAND fuzz_hosted "${SONORE_PLUGIN_DIR}" --steps $<IF:$<CONFIG:Debug>,300,3000>)
  set_tests_properties(fuzz_parsers fuzz_state fuzz_calls_synth fuzz_calls_ducker fuzz_calls_splitter
                       fuzz_calls_arp fuzz_calls_sampler fuzz_calls_trim fuzz_calls_reverb
                       fuzz_ui fuzz_widgets fuzz_graphics fuzz_hosted fuzz_midi_osc
                       fuzz_core_crypto fuzz_audio_io fuzz_core_data fuzz_plugin_state fuzz_user_presets
                       fuzz_gui_widgets fuzz_images fuzz_gui_infra fuzz_code_editor fuzz_system fuzz_modules
                       fuzz_javascript fuzz_app_infra
                       PROPERTIES TIMEOUT 600)
  # Every kind of MIDI a hosted VST3 emits, kept by the host.
  add_executable(vst3_host_midi_test tests/vst3_host_midi_test.cpp)
  target_link_libraries(vst3_host_midi_test PRIVATE sonore_sdk)
  target_include_directories(vst3_host_midi_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(vst3_host_midi_test PRIVATE dl)
  endif()
  add_test(NAME vst3_host_midi COMMAND vst3_host_midi_test "${SONORE_PLUGIN_DIR}")
  if(WIN32)
    # A web editor with no WebView2 runtime must fall back to the native one.
    add_executable(webview_fallback_test tests/webview_fallback_test.cpp)
    target_link_libraries(webview_fallback_test PRIVATE sonore_sdk)
    target_include_directories(webview_fallback_test PRIVATE
      "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
    add_test(NAME webview_fallback COMMAND webview_fallback_test "${SONORE_PLUGIN_DIR}")

    # These want a real page, which a build without WebView2 cannot show.
    if(SONORE_GUI)
      # What a web editor's page may do on a real WebView2: stay put, open no
      # windows, and come up at all past what NavigateToString takes.
      add_executable(webview_page_test tests/webview_page_test.cpp)
      target_link_libraries(webview_page_test PRIVATE sonore_sdk)
      target_compile_definitions(webview_page_test PRIVATE
        SONORE_WEB_EDITOR_GUIDE="${CMAKE_CURRENT_SOURCE_DIR}/docs/guides/web-editor.md")
      add_test(NAME webview_page COMMAND webview_page_test)

      # The page's process, and the browser's, ended under an open editor.
      add_executable(webview_crash_test tests/webview_crash_test.cpp)
      target_link_libraries(webview_crash_test PRIVATE sonore_sdk)
      add_test(NAME webview_crash COMMAND webview_crash_test)

      # A licensed build that is not activated shows its activation overlay --
      # the only place to enter a code -- on every open of its web editor.
      add_executable(licence_overlay_test tests/licence_overlay_test.cpp)
      target_link_libraries(licence_overlay_test PRIVATE sonore_sdk)
      add_test(NAME licence_overlay COMMAND licence_overlay_test)
    endif()

    # A WASAPI stream whose device is unplugged reports it and stops, driven
    # through a fake client that fails the way an invalidated one does.
    add_executable(wasapi_lost_test tests/wasapi_lost_test.cpp)
    target_link_libraries(wasapi_lost_test PRIVATE sonore_sdk)
    add_test(NAME wasapi_lost COMMAND wasapi_lost_test)

    # A video asks its device whether it is gone, against a stand-in for it.
    add_executable(video_device_lost_test tests/video_device_lost_test.cpp)
    target_link_libraries(video_device_lost_test PRIVATE sonore_sdk)
    add_test(NAME video_device_lost COMMAND video_device_lost_test)
  endif()

  # What every built plugin EXPORTS, read from the binary: the entry points
  # its format needs and nothing else. Hidden visibility and -Bsymbolic are
  # flags, and a flag that stops being applied fails silently -- two plugins
  # in one host resolving each other's inline descriptor -- so the artifact is
  # read back rather than the flag trusted.
  add_executable(exports_test tests/exports_test.cpp)
  target_compile_features(exports_test PRIVATE cxx_std_17)
  add_test(NAME exported_symbols COMMAND exports_test "${SONORE_PLUGIN_DIR}")
  # It looks in every folder, the one new_plugin is building in among them.
  if(TEST new_plugin)
    set_tests_properties(exported_symbols PROPERTIES DEPENDS new_plugin)
  endif()

  # A hosted plugin with its audio on one thread and its knobs on another.
  add_executable(host_threads_test tests/host_threads_test.cpp)
  target_link_libraries(host_threads_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(host_threads_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME host_threads COMMAND host_threads_test "${SONORE_PLUGIN_DIR}")

  # Hosting a plugin that is not ours: one module for all three formats, written
  # on the raw interfaces, that does what the specifications allow and ours do
  # not. Not in the plugin folder, where the tests above would take it for one of
  # ours.
  add_library(stranger_plugin MODULE tests/stranger_plugin.cpp)
  target_compile_features(stranger_plugin PRIVATE cxx_std_17)
  set_target_properties(stranger_plugin PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stranger"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stranger")
  target_include_directories(stranger_plugin PRIVATE
    "${SONORE_SDK_DIR}/third_party/clap/include" "${SONORE_SDK_DIR}/third_party/vst3"
    "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_executable(host_stranger_test tests/host_stranger_test.cpp)
  target_link_libraries(host_stranger_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(host_stranger_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_dependencies(host_stranger_test stranger_plugin)
  set(_needy)
  if(WIN32)
    # One that brings a library along, in a folder this test is not run from.
    add_library(companion SHARED tests/companion.cpp)
    target_compile_definitions(companion PRIVATE SONORE_TEST_COMPANION)
    add_library(needy_plugin MODULE tests/companion.cpp)
    target_link_libraries(needy_plugin PRIVATE companion)
    set_target_properties(companion needy_plugin PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/companion"
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/companion")
    add_dependencies(host_stranger_test needy_plugin)
    set(_needy $<TARGET_FILE:needy_plugin>)
  endif()
  add_test(NAME host_strangers COMMAND host_stranger_test $<TARGET_FILE:stranger_plugin> ${_needy})

  # What a DSP is told each channel is, in VST3, and what the matrix does with it.
  add_executable(vst3_layout_test tests/vst3_layout_test.cpp)
  target_link_libraries(vst3_layout_test PRIVATE sonore_sdk ${CMAKE_DL_LIBS})
  target_include_directories(vst3_layout_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_layouts COMMAND vst3_layout_test)

  # The text of an LV2 bundle, with awkward names in it.
  add_executable(lv2_bundle_test tests/lv2_bundle_test.cpp)
  target_link_libraries(lv2_bundle_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(lv2_bundle_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME lv2_bundle COMMAND lv2_bundle_test)

  # The editor opened and closed until a leak would show. WebView2's COM
  # objects leaked on every open once, found by reading; this measures the
  # process's handles and private bytes across cycles instead.
  add_executable(editor_soak_test tests/editor_soak_test.cpp)
  target_link_libraries(editor_soak_test PRIVATE sonore_sdk)
  target_include_directories(editor_soak_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  target_include_directories(editor_soak_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vst3)
  if(WIN32)
    target_link_libraries(editor_soak_test PRIVATE psapi)
    if(SONORE_GUI) # SonoreGuiProbe is a page
      add_test(NAME editor_soak COMMAND editor_soak_test "${SONORE_PLUGIN_DIR}/SonoreGuiProbe.clap" 12)
      # A native editor and a page, each added and removed past the 64 names a
      # window class of ours can have.
      add_test(NAME editor_reload COMMAND editor_soak_test --reload
               "${SONORE_PLUGIN_DIR}/SonoreTrim.clap" "${SONORE_PLUGIN_DIR}/SonoreGuiProbe.clap")
    endif()
  endif()

  # Render a file through a plugin with our own host: the reference half of
  # scripts/daw-render.mjs, which renders the same file in REAPER and compares.
  add_executable(render_tool tests/render_tool.cpp)
  target_link_libraries(render_tool PRIVATE sonore_sdk)
  target_include_directories(render_tool PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  target_include_directories(render_tool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/vst3)

  # The plugin graph, built from our own plugins: a chain, a parallel split,
  # and the delay compensation that is the whole reason it is a graph.
  add_executable(graph_test tests/graph_test.cpp)
  target_link_libraries(graph_test PRIVATE sonore_sdk)
  target_include_directories(graph_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include"
                                                "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME graph COMMAND graph_test "${SONORE_PLUGIN_DIR}")
  set_tests_properties(hosting PROPERTIES DEPENDS "clap_effect")

  # ── Real-time safety ───────────────────────────────────────────────────────
  # One binary per plugin, each compiling that plugin's source into itself so
  # global operator new can count what the wrapper and the DSP allocate.
  sonore_add_rt_test(rt_saturator SOURCES examples/saturator/plugin.cpp)
  sonore_add_rt_test(rt_synth     SOURCES examples/synth/plugin.cpp)
  sonore_add_rt_test(rt_ducker    SOURCES examples/ducker/plugin.cpp)
  sonore_add_rt_test(rt_splitter  SOURCES examples/splitter/plugin.cpp)
  sonore_add_rt_test(rt_arp       SOURCES examples/arp/plugin.cpp)
  sonore_add_rt_test(rt_sampler   SOURCES examples/sampler/plugin.cpp)
  sonore_add_rt_test(rt_reverb    SOURCES examples/reverb/plugin.cpp)
  # trim is the one example with a 64-bit path, so it is the one that makes the
  # audit's double-precision leg run at all; guiprobe is here because a fixture
  # that allocates on the audio thread would poison every GUI test that uses it.
  sonore_add_rt_test(rt_trim      SOURCES examples/trim/plugin.cpp)
  sonore_add_rt_test(rt_guiprobe  SOURCES examples/guiprobe/plugin.cpp)
  sonore_add_rt_test(rt_showcase  SOURCES examples/showcase/plugin.cpp)
  foreach(rt saturator synth ducker splitter arp sampler reverb trim guiprobe showcase)
    add_test(NAME rt_safety_${rt} COMMAND rt_${rt})
  endforeach()

  # The VST3 wrapper compiled into a test, as above, so its Instance can be
  # read: the editor's load meter and scope must be fed, at the real rate.
  # The CLAP wrapper compiled into a test the same way, its Instance read
  # after driving it through the C API.
  add_executable(clap_wrapper_test tests/clap_wrapper_test.cpp)
  target_link_libraries(clap_wrapper_test PRIVATE sonore_sdk)
  add_test(NAME clap_wrapper COMMAND clap_wrapper_test)
  add_executable(clap_preset_test tests/clap_preset_test.cpp)
  target_link_libraries(clap_preset_test PRIVATE sonore_sdk)
  add_test(NAME clap_preset COMMAND clap_preset_test)
  add_executable(clap_notes_test tests/clap_notes_test.cpp)
  target_link_libraries(clap_notes_test PRIVATE sonore_sdk)
  add_test(NAME clap_notes COMMAND clap_notes_test)

  add_executable(vst3_feeds_test tests/vst3_feeds_test.cpp)
  target_link_libraries(vst3_feeds_test PRIVATE sonore_sdk)
  target_include_directories(vst3_feeds_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_feeds COMMAND vst3_feeds_test)
  # Note offsets, zero-sample calls and blocks past the promised maximum.
  add_executable(vst3_events_test tests/vst3_events_test.cpp)
  target_link_libraries(vst3_events_test PRIVATE sonore_sdk)
  target_include_directories(vst3_events_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_events COMMAND vst3_events_test)
  # A bus the host has switched off, whose channels are null.
  add_executable(switched_off_bus_test tests/switched_off_bus_test.cpp)
  target_link_libraries(switched_off_bus_test PRIVATE sonore_sdk)
  target_include_directories(switched_off_bus_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME switched_off_bus COMMAND switched_off_bus_test)
  # A host's fade is the two ends of a line, and is followed between them.
  add_executable(vst3_curve_test tests/vst3_curve_test.cpp)
  target_link_libraries(vst3_curve_test PRIVATE sonore_sdk)
  target_include_directories(vst3_curve_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_curve COMMAND vst3_curve_test)
  # What VST3 promises a host that no example would show to be broken.
  add_executable(vst3_contract_test tests/vst3_contract_test.cpp)
  target_link_libraries(vst3_contract_test PRIVATE sonore_sdk)
  target_include_directories(vst3_contract_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_contract COMMAND vst3_contract_test)
  # What a player does, as each host says it and as the DSP hears it.
  add_executable(midi_in_test tests/midi_in_test.cpp)
  target_link_libraries(midi_in_test PRIVATE sonore_sdk)
  target_include_directories(midi_in_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3"
    "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME midi_in COMMAND midi_in_test)
  # What a DSP asks of its wrapper: the alignment of its members, its tail.
  add_executable(dsp_contract_test tests/dsp_contract_test.cpp)
  target_link_libraries(dsp_contract_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(dsp_contract_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3"
    "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(APPLE)
    target_link_libraries(dsp_contract_test PRIVATE "-framework AudioToolbox" "-framework CoreMIDI"
      "-framework CoreAudio" "-framework CoreFoundation" "-framework AppKit" "-framework WebKit" objc)
  endif()
  add_test(NAME dsp_contract COMMAND dsp_contract_test)
  # One that throws where a host has called it, which is not to end the host.
  add_executable(throwing_dsp_test tests/throwing_dsp_test.cpp)
  target_link_libraries(throwing_dsp_test PRIVATE sonore_sdk Threads::Threads ${CMAKE_DL_LIBS})
  target_include_directories(throwing_dsp_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3"
    "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(APPLE)
    target_link_libraries(throwing_dsp_test PRIVATE "-framework AudioToolbox" "-framework CoreMIDI"
      "-framework CoreAudio" "-framework CoreFoundation" "-framework AppKit" "-framework WebKit" objc)
  endif()
  add_test(NAME throwing_dsp COMMAND throwing_dsp_test)
  # The crossfade every format bypasses through, pressed at any moment.
  add_executable(bypass_test tests/bypass_test.cpp)
  target_link_libraries(bypass_test PRIVATE sonore_sdk)
  add_test(NAME bypass COMMAND bypass_test)
  # Which knobs of a hardware controller move what.
  add_executable(remote_controls_test tests/remote_controls_test.cpp)
  target_link_libraries(remote_controls_test PRIVATE sonore_sdk)
  add_test(NAME remote_controls COMMAND remote_controls_test)
  add_test(NAME remote_controls_groups COMMAND remote_controls_test groups)
  # A DSP that reports its own state changes, in both precisions.
  add_executable(vst3_dirty_test tests/vst3_dirty_test.cpp)
  target_link_libraries(vst3_dirty_test PRIVATE sonore_sdk Threads::Threads)
  target_include_directories(vst3_dirty_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_dirty COMMAND vst3_dirty_test)
  # The plugin removed while its file dialog is up.
  add_executable(closed_in_dialog_test tests/closed_in_dialog_test.cpp)
  target_link_libraries(closed_in_dialog_test PRIVATE sonore_sdk)
  target_include_directories(closed_in_dialog_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3"
    "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME closed_in_dialog COMMAND closed_in_dialog_test)
  # The user's presets on a plugin's own page, in the formats that share a
  # process with the plugin and in LV2, and by a real page where there is one.
  add_executable(page_presets_test tests/page_presets_test.cpp)
  target_link_libraries(page_presets_test PRIVATE sonore_sdk)
  target_include_directories(page_presets_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3"
    "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND X11_FOUND) # the window its page opens in
    target_compile_definitions(page_presets_test PRIVATE SONORE_TEST_X11=1)
    target_link_libraries(page_presets_test PRIVATE ${X11_X11_LIB} ${CMAKE_DL_LIBS})
    target_include_directories(page_presets_test PRIVATE ${X11_X11_INCLUDE_PATH})
  endif()
  add_test(NAME page_presets COMMAND page_presets_test)
  # A note effect emitting every kind of MIDI message.
  add_executable(vst3_midiout_test tests/vst3_midiout_test.cpp)
  target_link_libraries(vst3_midiout_test PRIVATE sonore_sdk)
  target_include_directories(vst3_midiout_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_midiout COMMAND vst3_midiout_test)
  # A note-on's own tuning, in cents, reaching an expressive DSP.
  add_executable(vst3_tuning_test tests/vst3_tuning_test.cpp)
  target_link_libraries(vst3_tuning_test PRIVATE sonore_sdk)
  target_include_directories(vst3_tuning_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME vst3_tuning COMMAND vst3_tuning_test)
  # The names of a drum kit's keys, in both formats that have a place for them.
  add_executable(note_names_test tests/note_names_test.cpp)
  target_link_libraries(note_names_test PRIVATE sonore_sdk)
  target_include_directories(note_names_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME note_names COMMAND note_names_test)
  add_executable(param_indication_test tests/param_indication_test.cpp)
  target_link_libraries(param_indication_test PRIVATE sonore_sdk)
  add_test(NAME param_indication COMMAND param_indication_test)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Fonts in a folder no list of paths knows, found through fontconfig.
    add_executable(desktop_fonts_test tests/desktop_fonts_test.cpp)
    target_link_libraries(desktop_fonts_test PRIVATE sonore_sdk Threads::Threads)
    add_test(NAME desktop_fonts COMMAND desktop_fonts_test)
  endif()
  # Where a host finds what is installed, in folders the test makes.
  add_executable(plugin_folders_test tests/plugin_folders_test.cpp)
  target_link_libraries(plugin_folders_test PRIVATE sonore_sdk ${CMAKE_DL_LIBS})
  if(NOT WIN32)
    target_link_libraries(plugin_folders_test PRIVATE Threads::Threads)
  endif()
  add_test(NAME plugin_folders COMMAND plugin_folders_test)
  # Wheels and MPE from an editor, native or a page, to the DSP.
  add_executable(editor_midi_test tests/editor_midi_test.cpp)
  target_link_libraries(editor_midi_test PRIVATE sonore_sdk)
  target_include_directories(editor_midi_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  add_test(NAME editor_midi COMMAND editor_midi_test)
  # The MIDI stack's portable half against the inputs a review broke it with.
  add_executable(midi_stack_test tests/midi_stack_test.cpp)
  target_link_libraries(midi_stack_test PRIVATE sonore_sdk)
  # It opens the MIDI ports, so it needs the backends' libraries.
  if(APPLE)
    target_link_libraries(midi_stack_test PRIVATE
      "-framework CoreMIDI" "-framework CoreFoundation" objc)
  elseif(UNIX)
    target_link_libraries(midi_stack_test PRIVATE dl Threads::Threads)
  elseif(WIN32)
    target_link_libraries(midi_stack_test PRIVATE winmm)
  endif()
  add_test(NAME midi_stack COMMAND midi_stack_test)
  # Application as real processes: one instance, its lock, its signals.
  if(UNIX AND NOT APPLE)
    add_executable(application_linux_test tests/application_linux_test.cpp)
    target_link_libraries(application_linux_test PRIVATE sonore_sdk dl Threads::Threads)
    add_test(NAME application_linux COMMAND application_linux_test)
    add_executable(message_box_test tests/message_box_test.cpp)
    target_link_libraries(message_box_test PRIVATE sonore_sdk dl Threads::Threads)
    add_test(NAME message_box COMMAND message_box_test)
    add_executable(file_dialog_test tests/file_dialog_test.cpp)
    target_link_libraries(file_dialog_test PRIVATE sonore_sdk dl Threads::Threads)
    add_test(NAME file_dialog COMMAND file_dialog_test)
    add_executable(notification_linux_test tests/notification_linux_test.cpp)
    target_link_libraries(notification_linux_test PRIVATE sonore_sdk dl Threads::Threads)
    add_test(NAME notification_linux COMMAND notification_linux_test)
  elseif(APPLE)
    add_executable(application_mac_test tests/application_mac_test.cpp)
    target_link_libraries(application_mac_test PRIVATE sonore_sdk "-framework AppKit" objc)
    add_test(NAME application_mac COMMAND application_mac_test)
    add_executable(message_box_test tests/message_box_test.cpp)
    target_link_libraries(message_box_test PRIVATE sonore_sdk "-framework AppKit" objc)
    add_test(NAME message_box COMMAND message_box_test)
  endif()
  # PluginGraph against in-memory nodes whose latency the test moves.
  add_executable(graph_unit_test tests/graph_unit_test.cpp)
  target_link_libraries(graph_unit_test PRIVATE sonore_sdk)
  target_include_directories(graph_unit_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include"
                                                    "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX)
    target_link_libraries(graph_unit_test PRIVATE dl)
  endif()
  add_test(NAME graph_unit COMMAND graph_unit_test)
  # The headers as a user's project includes them: all of <windows.h> first,
  # and plugin_cache.h with no VST3 SDK on the path (a CLAP-only host). Built
  # WITHOUT third_party/vst3 on purpose; it passes by compiling.
  add_executable(build_shapes_test tests/build_shapes_test.cpp)
  target_link_libraries(build_shapes_test PRIVATE sonore_sdk)
  if(UNIX)
    target_link_libraries(build_shapes_test PRIVATE dl)
  endif()
  add_test(NAME build_shapes COMMAND build_shapes_test)

  # The SAME sources, built as VST3 and driven by a VST3 host. Normalised
  # parameters, COM refcounting and bus arrangements are where a wrapper goes
  # silently wrong, so each is asserted against the shipped artifact.
  sonore_add_vst3(SonoreDuckerVST3 SOURCES examples/ducker/plugin.cpp)
  sonore_add_vst3(SonoreTrimVST3 SOURCES examples/trim/plugin.cpp)
  sonore_add_vst3(SonoreSplitterVST3 SOURCES examples/splitter/plugin.cpp)
  sonore_add_vst3(SonoreArpVST3 SOURCES examples/arp/plugin.cpp)
  sonore_add_vst3(SonoreSamplerVST3 SOURCES examples/sampler/plugin.cpp)
  sonore_add_vst3(SonoreReverbVST3 SOURCES examples/reverb/plugin.cpp)

  # macOS only; built and auval-validated by the SDK workflow on a Mac.
  sonore_add_au(SonoreDuckerAU NAME "Sonore Ducker" SUBTYPE "Duk1" MANUFACTURER "Sonr" VENDOR "Sonorie" SOURCES examples/ducker/plugin.cpp)
  sonore_add_au(SonoreTrimAU NAME "Sonore Trim" SUBTYPE "Trm1" MANUFACTURER "Sonr" VENDOR "Sonorie" SOURCES examples/trim/plugin.cpp)
  sonore_add_au(SonoreSplitterAU NAME "Sonore Splitter" SUBTYPE "Spl1" MANUFACTURER "Sonr" VENDOR "Sonorie" SOURCES examples/splitter/plugin.cpp)
  sonore_add_au(SonoreArpAU NAME "Sonore Arp" SUBTYPE "Arp1" MANUFACTURER "Sonr" VENDOR "Sonorie" TYPE "aumu" SOURCES examples/arp/plugin.cpp)
  sonore_add_au(SonoreSamplerAU NAME "Sonore Sampler" SUBTYPE "Smp1" MANUFACTURER "Sonr" VENDOR "Sonorie" TYPE "aumu" SOURCES examples/sampler/plugin.cpp)
  sonore_add_au(SonoreReverbAU NAME "Sonore Reverb" SUBTYPE "Rvb1" MANUFACTURER "Sonr" VENDOR "Sonorie" TYPE "aufx" SOURCES examples/reverb/plugin.cpp)
  # The note effect as an AUv3: MIDI in, MIDI out through the host's block.
  sonore_add_auv3(SonoreArpAUv3 NAME "Sonore Arp" SUBTYPE "Arp3" MANUFACTURER "Sonr" VENDOR "Sonorie" TYPE "aumu"
    SOURCES examples/arp/plugin.cpp)
  # The AUv3 wrapper driven in process as a host drives it (tests/
  # auv3_selftest.cpp): an effect, an instrument and a note effect. auval
  # checks the built extensions on CI's Mac as well, across the process
  # boundary these cannot reach.
  if(APPLE)
    # The Audio Unit wrapper called as a host calls it, against Apple's own
    # frameworks; elsewhere sdk-verify only parses the file.
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "iOS")
      add_executable(au_calls_test tests/au_syntax.cpp)
      target_link_libraries(au_calls_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreFoundation" "-framework AppKit" objc)
      add_test(NAME au_calls COMMAND au_calls_test)
      # Its editors, as a host's AUEventListener hears them.
      add_executable(au_edits_test tests/au_edits_test.cpp)
      target_link_libraries(au_edits_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      add_test(NAME au_edits COMMAND au_edits_test)
      # What it is fed, told and asked, by Apple's own dispatcher.
      add_executable(au_host_test tests/au_host_test.cpp)
      target_link_libraries(au_host_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      add_test(NAME au_host COMMAND au_host_test)
      # Which speaker it is told each channel is.
      add_executable(au_layout_test tests/au_layout_test.cpp)
      target_link_libraries(au_layout_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      add_test(NAME au_layout COMMAND au_layout_test)
      # Its parameters renamed while host_au.h holds it.
      add_executable(au_rename_test tests/au_rename_test.cpp)
      target_link_libraries(au_rename_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      add_test(NAME au_rename COMMAND au_rename_test)
      # And what it plays, SysEx included.
      add_executable(au_midi_out_test tests/au_midi_out_test.cpp)
      target_link_libraries(au_midi_out_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      add_test(NAME au_midi_out COMMAND au_midi_out_test)
      # Where the song is, told to an Audio Unit by host_au.h.
      add_executable(au_transport_test tests/host_transport_test.cpp)
      target_compile_definitions(au_transport_test PRIVATE SONORE_BUILD_AU)
      target_link_libraries(au_transport_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      target_include_directories(au_transport_test PRIVATE
        "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
      add_test(NAME au_transport COMMAND au_transport_test)
      add_executable(au_automation_test tests/host_automation_test.cpp)
      target_compile_definitions(au_automation_test PRIVATE SONORE_BUILD_AU)
      target_link_libraries(au_automation_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      target_include_directories(au_automation_test PRIVATE
        "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
      add_test(NAME au_automation COMMAND au_automation_test)
      add_executable(au_state_test tests/host_state_test.cpp)
      target_compile_definitions(au_state_test PRIVATE SONORE_BUILD_AU)
      target_link_libraries(au_state_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      target_include_directories(au_state_test PRIVATE
        "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
      add_test(NAME au_state COMMAND au_state_test)
      # The built plugins' editors, opened the way a DAW opens them and by
      # Apple's own hosting, and the units from three threads at once.
      add_executable(mac_editor_test tests/mac_editor_test.cpp)
      target_link_libraries(mac_editor_test PRIVATE sonore_sdk "-framework AudioToolbox" "-framework CoreFoundation" objc)
      target_include_directories(mac_editor_test PRIVATE
        "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
      add_dependencies(mac_editor_test SonoreSynth SonoreSynthVST3 SonoreSynthAU
        SonoreSaturator SonoreSaturatorVST3 SonoreSaturatorAU)
      add_test(NAME mac_editors COMMAND mac_editor_test "${SONORE_PLUGIN_DIR}")
      add_test(NAME mac_editors_au COMMAND mac_editor_test "${SONORE_PLUGIN_DIR}" au)
      add_executable(mac_threads_test tests/mac_threads_test.cpp)
      target_link_libraries(mac_threads_test PRIVATE sonore_sdk "-framework AudioToolbox" "-framework CoreFoundation")
      add_dependencies(mac_threads_test SonoreSynthAU SonoreSaturatorAU)
      add_test(NAME mac_threads COMMAND mac_threads_test "${SONORE_PLUGIN_DIR}")
      # The default device, opened and run: silence, in real time.
      add_executable(core_audio_test tests/core_audio_test.cpp)
      target_link_libraries(core_audio_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudio" "-framework CoreFoundation")
      add_test(NAME core_audio COMMAND core_audio_test)
      # And its sidechain and extra outputs.
      add_executable(au_side_bus_test tests/host_side_bus_test.cpp)
      target_compile_definitions(au_side_bus_test PRIVATE SONORE_BUILD_AU)
      target_link_libraries(au_side_bus_test PRIVATE sonore_sdk
        "-framework AudioToolbox" "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation"
        "-framework AppKit" "-framework WebKit" objc)
      target_include_directories(au_side_bus_test PRIVATE
        "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
      add_test(NAME au_side_bus COMMAND au_side_bus_test)
      # The AUv3's, its corner dragged, as a host watching its size hears it.
      add_executable(auv3_editor_test tests/auv3_editor_test.cpp)
      target_link_libraries(auv3_editor_test PRIVATE sonore_sdk
        "-framework Foundation" "-framework AudioToolbox" "-framework AVFoundation" "-framework CoreAudioKit"
        "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation" "-framework WebKit"
        "-framework AppKit" objc)
      target_compile_definitions(auv3_editor_test PRIVATE SONORE_BUILD_AUV3=1)
      add_test(NAME auv3_editor COMMAND auv3_editor_test)
      # Its second output, its key and its ramps, and a reset while it plays.
      add_executable(auv3_host_test tests/auv3_host_test.cpp)
      target_link_libraries(auv3_host_test PRIVATE sonore_sdk
        "-framework Foundation" "-framework AudioToolbox" "-framework AVFoundation" "-framework CoreAudioKit"
        "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation" "-framework WebKit"
        "-framework AppKit" objc)
      target_compile_definitions(auv3_host_test PRIVATE SONORE_BUILD_AUV3=1)
      add_test(NAME auv3_host COMMAND auv3_host_test)
      # Which speaker it is told each channel is.
      add_executable(auv3_layout_test tests/au_layout_test.cpp)
      target_link_libraries(auv3_layout_test PRIVATE sonore_sdk
        "-framework Foundation" "-framework AudioToolbox" "-framework AVFoundation" "-framework CoreAudioKit"
        "-framework CoreMIDI" "-framework CoreAudio" "-framework CoreFoundation" "-framework WebKit"
        "-framework AppKit" objc)
      target_compile_definitions(auv3_layout_test PRIVATE SONORE_BUILD_AUV3=1)
      add_test(NAME auv3_layout COMMAND auv3_layout_test)
    endif()
    # The page's process ended under an open web editor (Windows' half of the
    # same test is built with the WebView2 ones).
    add_executable(webview_crash_test tests/webview_crash_test.cpp)
    target_link_libraries(webview_crash_test PRIVATE sonore_sdk
      "-framework WebKit" "-framework Cocoa" "-framework CoreFoundation" objc)
    add_test(NAME webview_crash COMMAND webview_crash_test)
    foreach(_ex saturator synth arp)
      add_executable(auv3_selftest_${_ex} tests/auv3_selftest.cpp examples/${_ex}/plugin.cpp)
      target_link_libraries(auv3_selftest_${_ex} PRIVATE sonore_sdk
        "-framework Foundation" "-framework AudioToolbox" "-framework AVFoundation"
        "-framework CoreAudioKit" "-framework CoreMIDI" "-framework CoreFoundation" "-framework WebKit" objc)
      if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
        target_link_libraries(auv3_selftest_${_ex} PRIVATE "-framework UIKit")
      else()
        target_link_libraries(auv3_selftest_${_ex} PRIVATE "-framework AppKit")
      endif()
      target_compile_definitions(auv3_selftest_${_ex} PRIVATE SONORE_BUILD_AUV3=1)
    endforeach()
    add_test(NAME auv3_effect COMMAND auv3_selftest_saturator --effect --params 4 --presets 3 --subtype Sat9)
    add_test(NAME auv3_instrument COMMAND auv3_selftest_synth --instrument --params 22 --presets 0 --subtype Syn9)
    add_test(NAME auv3_midi_out COMMAND auv3_selftest_arp --instrument --midi-out --params 3 --subtype Arp9)
    # Freed memory scribbled over, here and (SIMCTL_CHILD_) in the simulator:
    # a unit read after it is freed then fails every time, where the Mac's
    # allocator once left a freed one readable and the test passed.
    set_tests_properties(auv3_effect auv3_instrument auv3_midi_out PROPERTIES
      ENVIRONMENT "MallocScribble=1;SIMCTL_CHILD_MallocScribble=1")
  endif()

  add_executable(vst3_host_test tests/vst3_host_test.cpp)
  target_link_libraries(vst3_host_test PRIVATE sonore_sdk)
  target_include_directories(vst3_host_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(vst3_host_test PRIVATE dl)
  endif()
  add_test(NAME vst3_effect COMMAND vst3_host_test $<TARGET_FILE:SonoreSaturatorVST3>)
  add_test(NAME vst3_instrument COMMAND vst3_host_test $<TARGET_FILE:SonoreSynthVST3>
                                        --expect-mpe --expect-pressure
           --expect-native-editor --expect-sample-accurate)
  add_test(NAME vst3_sidechain COMMAND vst3_host_test $<TARGET_FILE:SonoreDuckerVST3>
                                       --expect-sidechain)
  add_test(NAME vst3_channels COMMAND vst3_host_test $<TARGET_FILE:SonoreTrimVST3>
                                      --expect-channels 1 8 --expect-native-editor)
  # The generic editor, which a plugin with none of its own opens, and a drag on
  # it: a fixture, since every example draws its own.
  sonore_add_vst3(SonoreGenericEditorFixture SOURCES tests/generic_editor_fixture.cpp)
  set_target_properties(SonoreGenericEditorFixture PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_test(NAME vst3_generic_editor COMMAND vst3_host_test $<TARGET_FILE:SonoreGenericEditorFixture>
                                            --expect-native-editor --drag-native-editor)
  add_test(NAME vst3_aux_outs COMMAND vst3_host_test $<TARGET_FILE:SonoreSplitterVST3>
                                      --expect-aux-outs 2)
  add_test(NAME vst3_midi_out COMMAND vst3_host_test $<TARGET_FILE:SonoreArpVST3>
                                      --expect-midi-out)
  add_test(NAME vst3_sampler COMMAND vst3_host_test $<TARGET_FILE:SonoreSamplerVST3>
                                     --expect-mpe)
  add_test(NAME vst3_reverb COMMAND vst3_host_test $<TARGET_FILE:SonoreReverbVST3>)
  add_test(NAME vst3_showcase COMMAND vst3_host_test $<TARGET_FILE:SonoreShowcaseVST3> --expect-native-editor)

  # sonore/host.h gives back every VST3 reference it takes: a plugin counting
  # its own live DSPs reads 1 loaded and 0 unloaded. Built outside the scanned
  # folder, where exports_test and every scan hold plugins to the shipped
  # ones' rules.
  sonore_add_vst3(SonoreLifetimeFixture SOURCES tests/lifetime_fixture.cpp)
  set_target_properties(SonoreLifetimeFixture PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_executable(vst3_lifetime_test tests/vst3_lifetime_test.cpp)
  target_link_libraries(vst3_lifetime_test PRIVATE sonore_sdk)
  target_include_directories(vst3_lifetime_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(vst3_lifetime_test PRIVATE dl)
  endif()
  if(APPLE)
    set(_lifetime_fixture "$<TARGET_BUNDLE_DIR:SonoreLifetimeFixture>")
  else()
    set(_lifetime_fixture "$<TARGET_FILE:SonoreLifetimeFixture>")
  endif()
  add_test(NAME vst3_lifetime COMMAND vst3_lifetime_test "${_lifetime_fixture}")

  # A CLAP editor that reports itself destroyed, written against the raw API
  # because the SDK's wrapper never does: host.h must answer with destroy().
  add_library(SonoreGuiClosedFixture MODULE tests/gui_closed_fixture.cpp)
  target_compile_features(SonoreGuiClosedFixture PRIVATE cxx_std_17)
  target_include_directories(SonoreGuiClosedFixture PRIVATE
    "${SONORE_SDK_DIR}/third_party/clap/include")
  set_target_properties(SonoreGuiClosedFixture PROPERTIES
    PREFIX "" SUFFIX ".clap"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_executable(host_gui_closed_test tests/host_gui_closed_test.cpp)
  target_link_libraries(host_gui_closed_test PRIVATE sonore_sdk)
  target_include_directories(host_gui_closed_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_gui_closed_test PRIVATE dl)
  endif()
  add_test(NAME host_gui_closed
           COMMAND host_gui_closed_test "$<TARGET_FILE:SonoreGuiClosedFixture>")

  # A CLAP plugin that counts flush() calls landing inside process(), against
  # the raw API: host.h must never make one while audio runs.
  add_library(SonoreFlushFixture MODULE tests/flush_fixture.cpp)
  target_compile_features(SonoreFlushFixture PRIVATE cxx_std_17)
  target_include_directories(SonoreFlushFixture PRIVATE
    "${SONORE_SDK_DIR}/third_party/clap/include")
  set_target_properties(SonoreFlushFixture PROPERTIES
    PREFIX "" SUFFIX ".clap"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_executable(host_flush_test tests/host_flush_test.cpp)
  target_link_libraries(host_flush_test PRIVATE sonore_sdk)
  target_include_directories(host_flush_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_flush_test PRIVATE dl Threads::Threads)
  endif()
  # On a Mac a plugin is its bundle: the file inside is nothing a host opens.
  set(_double_fixture)
  if(TARGET SonoreDoubleFixture)
    if(APPLE)
      set(_double_fixture "$<TARGET_BUNDLE_DIR:SonoreDoubleFixture>")
    else()
      set(_double_fixture "$<TARGET_FILE:SonoreDoubleFixture>")
    endif()
  endif()
  add_test(NAME host_flush
           COMMAND host_flush_test "$<TARGET_FILE:SonoreFlushFixture>" ${_double_fixture})

  # Two CLAP plugins in one file, 250 and 4000 parameters, each reporting
  # every parameter every block: the host's id-to-position lookup must not
  # scale with the count.
  add_library(SonoreParamsFixture MODULE tests/params_fixture.cpp)
  target_compile_features(SonoreParamsFixture PRIVATE cxx_std_17)
  target_include_directories(SonoreParamsFixture PRIVATE
    "${SONORE_SDK_DIR}/third_party/clap/include")
  set_target_properties(SonoreParamsFixture PROPERTIES
    PREFIX "" SUFFIX ".clap"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_executable(host_params_test tests/host_params_test.cpp)
  target_link_libraries(host_params_test PRIVATE sonore_sdk)
  target_include_directories(host_params_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_params_test PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME host_params
           COMMAND host_params_test "$<TARGET_FILE:SonoreParamsFixture>")

  # CLAP plugins with a sidechain, stereo-only and mono-only ports, each
  # counting every block whose buffers do not match what it declared.
  add_library(SonoreBusFixture MODULE tests/bus_fixture.cpp)
  target_compile_features(SonoreBusFixture PRIVATE cxx_std_17)
  target_include_directories(SonoreBusFixture PRIVATE
    "${SONORE_SDK_DIR}/third_party/clap/include")
  set_target_properties(SonoreBusFixture PROPERTIES
    PREFIX "" SUFFIX ".clap"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_executable(host_bus_test tests/host_bus_test.cpp)
  target_link_libraries(host_bus_test PRIVATE sonore_sdk)
  target_include_directories(host_bus_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_bus_test PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME host_bus
           COMMAND host_bus_test "$<TARGET_FILE:SonoreBusFixture>")

  # A VST3 binary that is nothing but its module entry and exit, counting
  # both: host.h must call the exit once per entry that succeeded.
  add_library(SonoreModuleFixture MODULE tests/module_fixture.cpp)
  target_compile_features(SonoreModuleFixture PRIVATE cxx_std_17)
  set_target_properties(SonoreModuleFixture PROPERTIES
    PREFIX "" SUFFIX ".vst3"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  # A bare .vst3 file on every platform: describeFile() knows a VST3 by its
  # extension, and these were named .so on Linux, so the scan never entered
  # them there. Being .vst3, exported_symbols reads them as plugins, and on
  # Linux gcc exports the standard library's instantiations without a list.
  if(UNIX AND NOT APPLE)
    _sonore_plugin_exports(SonoreModuleFixture GetPluginFactory ModuleEntry ModuleExit)
  endif()
  # VST3 processors written against the C API -- one with a sidechain bus,
  # one that takes stereo only -- counting every block whose buses differ
  # from the arrangements they agreed to.
  add_library(SonoreVst3BusFixture MODULE tests/vst3_bus_fixture.cpp)
  target_compile_features(SonoreVst3BusFixture PRIVATE cxx_std_17)
  target_include_directories(SonoreVst3BusFixture PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  set_target_properties(SonoreVst3BusFixture PROPERTIES
    PREFIX "" SUFFIX ".vst3"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  if(UNIX AND NOT APPLE)
    _sonore_plugin_exports(SonoreVst3BusFixture GetPluginFactory ModuleEntry ModuleExit)
  endif()
  add_executable(vst3_bus_test tests/vst3_bus_test.cpp)
  target_link_libraries(vst3_bus_test PRIVATE sonore_sdk)
  target_include_directories(vst3_bus_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(vst3_bus_test PRIVATE dl)
  endif()
  add_test(NAME vst3_bus COMMAND vst3_bus_test "$<TARGET_FILE:SonoreVst3BusFixture>")

  # A VST3 plugin with a separate controller class, against the C API: the
  # controller's edits must reach the processor and the halves be connected.
  add_library(SonoreVst3SplitFixture MODULE tests/vst3_split_fixture.cpp)
  target_compile_features(SonoreVst3SplitFixture PRIVATE cxx_std_17)
  target_include_directories(SonoreVst3SplitFixture PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  set_target_properties(SonoreVst3SplitFixture PROPERTIES
    PREFIX "" SUFFIX ".vst3"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  if(UNIX AND NOT APPLE)
    _sonore_plugin_exports(SonoreVst3SplitFixture GetPluginFactory ModuleEntry ModuleExit)
  endif()
  add_executable(vst3_split_test tests/vst3_split_test.cpp)
  target_link_libraries(vst3_split_test PRIVATE sonore_sdk)
  target_include_directories(vst3_split_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(vst3_split_test PRIVATE dl)
  endif()
  add_test(NAME vst3_split COMMAND vst3_split_test "$<TARGET_FILE:SonoreVst3SplitFixture>")

  add_executable(vst3_module_test tests/vst3_module_test.cpp)
  target_link_libraries(vst3_module_test PRIVATE sonore_sdk)
  target_include_directories(vst3_module_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(vst3_module_test PRIVATE dl)
  endif()
  add_test(NAME vst3_module
           COMMAND vst3_module_test "$<TARGET_FILE:SonoreModuleFixture>")

  # A raw LV2 bundle with audio, CV and control ports that records the bundle
  # path it is given and any port left unconnected at run().
  set(_lv2_ports_bundle "${CMAKE_CURRENT_BINARY_DIR}/fixtures/SonorePortsFixture.lv2")
  add_library(SonorePortsFixture MODULE tests/lv2_ports_fixture.cpp)
  target_compile_features(SonorePortsFixture PRIVATE cxx_std_17)
  target_include_directories(SonorePortsFixture PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  set_target_properties(SonorePortsFixture PROPERTIES
    PREFIX ""
    # A generator expression, so multi-config generators do not add a
    # per-configuration folder between the binary and its manifest.
    LIBRARY_OUTPUT_DIRECTORY "$<1:${_lv2_ports_bundle}>")
  # It sits in an LV2 bundle, so exported_symbols reads it as a plugin, and
  # gcc exported its std::vector<uint32_t> instantiations without the list.
  _sonore_plugin_exports(SonorePortsFixture lv2_descriptor lv2ui_descriptor)
  file(GENERATE OUTPUT "${_lv2_ports_bundle}/manifest.ttl" CONTENT
"@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .
<urn:sonore:test:lv2-ports> a lv2:Plugin ;
  lv2:binary <$<TARGET_FILE_NAME:SonorePortsFixture>> ;
  rdfs:seeAlso <ports.ttl> .
")
  file(WRITE "${_lv2_ports_bundle}/ports.ttl"
"@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-ports> a lv2:Plugin ;
  doap:name \"Sonore LV2 Ports Fixture\" ;
  lv2:port [ a lv2:AudioPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol \"in\" ; lv2:name \"In\" ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 1 ; lv2:symbol \"out\" ; lv2:name \"Out\" ] ,
    [ a lv2:CVPort , lv2:InputPort ; lv2:index 2 ; lv2:symbol \"mod\" ; lv2:name \"Mod\" ] ,
    [ a lv2:CVPort , lv2:OutputPort ; lv2:index 3 ; lv2:symbol \"env\" ; lv2:name \"Env\" ] ,
    [ a lv2:ControlPort , lv2:InputPort ; lv2:index 4 ; lv2:symbol \"gain\" ; lv2:name \"Gain\" ;
      lv2:default 1.0 ; lv2:minimum 0.0 ; lv2:maximum 2.0 ] .
")
  add_executable(lv2_ports_test tests/lv2_ports_test.cpp)
  target_link_libraries(lv2_ports_test PRIVATE sonore_sdk)
  target_include_directories(lv2_ports_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(lv2_ports_test PRIVATE dl)
  endif()
  add_dependencies(lv2_ports_test SonorePortsFixture)
  add_test(NAME lv2_ports COMMAND lv2_ports_test "${_lv2_ports_bundle}")

  # The standalone, judged by its own offline render: no device, no display,
  # so these run anywhere ctest does.
  sonore_add_standalone(SonoreSaturatorApp SOURCES examples/saturator/plugin.cpp)
  sonore_add_standalone(SonoreSynthApp SOURCES examples/synth/plugin.cpp)
  # The arpeggiator: the only example whose output is NOTES, and therefore the
  # only one that proves the standalone can play them anywhere.
  sonore_add_standalone(SonoreArpApp SOURCES examples/arp/plugin.cpp)
  sonore_enable_asio(SonoreSaturatorApp)
  sonore_enable_asio(SonoreSynthApp)

  add_test(NAME standalone_effect COMMAND SonoreSaturatorApp --verify)
  add_test(NAME standalone_instrument COMMAND SonoreSynthApp --verify)
  add_test(NAME standalone_midi_out COMMAND SonoreArpApp --verify)
  sonore_add_standalone(SonoreShowcaseApp SOURCES examples/showcase/plugin.cpp)
  if(UNIX)
    # The standalone's window round a plugin's own editor; Windows' is driven
    # by hand. On Linux it wants a display, and says SKIP without one.
    sonore_add_standalone(standalone_editor_test SOURCES tests/standalone_editor_test.cpp)
    add_test(NAME standalone_editor COMMAND standalone_editor_test)
  endif()
  add_test(NAME standalone_showcase COMMAND SonoreShowcaseApp --verify)
  # The showcase compiled into a test, as rt_safety does it: its DSP, its curve
  # compiler, and its editor rendered into a Bitmap and driven -- menus, the
  # ColourSelector, a drag, undo, presets -- with four lambdas for a host.
  add_executable(showcase_test tests/showcase_test.cpp)
  target_link_libraries(showcase_test PRIVATE sonore_sdk)
  add_test(NAME showcase COMMAND showcase_test)
  # User presets: the file format and its damage, names for every filesystem,
  # the folder's operations, the showcase compiled in as a CLAP (and its VST3
  # wrapper, for the class id a .vstpreset carries) with its preset bar driven
  # headless, CLAP preset discovery and preset-load, and presets loaded while
  # audio runs with no allocation on the audio thread.
  add_executable(user_presets_test tests/user_presets_test.cpp)
  target_link_libraries(user_presets_test PRIVATE sonore_sdk Threads::Threads)
  target_include_directories(user_presets_test PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(user_presets_test PRIVATE dl)
  endif()
  add_test(NAME user_presets COMMAND user_presets_test)
  # The player, headless: a null device, every sample checked, the window's
  # content drawn into a Bitmap.
  add_test(NAME player_verify
           COMMAND SonorePlayer --verify "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/tonal.wav")
  add_test(NAME standalone_render_seconds
           COMMAND "${CMAKE_COMMAND}" "-DAPP=$<TARGET_FILE:SonoreSaturatorApp>"
                   "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/render_seconds.wav"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/render_seconds.cmake")
  # A keyboard that is pulled out, against a stand-in for the library that knows
  # of it. In a folder of its own: beside the other tests they would find it too.
  if(WIN32)
    add_library(fake_winmm SHARED tests/fake_winmm.cpp)
    target_compile_features(fake_winmm PRIVATE cxx_std_17)
    sonore_add_standalone(windows_midi_test SOURCES tests/windows_midi_test.cpp)
    add_dependencies(windows_midi_test fake_winmm)
    set_target_properties(fake_winmm PROPERTIES PREFIX "" OUTPUT_NAME winmm)
    set_target_properties(fake_winmm windows_midi_test PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/winmidi"
      ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/winmidi")
    add_test(NAME windows_midi COMMAND windows_midi_test)
  endif()

  # What a plugin is told of the song a MIDI file is.
  sonore_add_standalone(standalone_clock_test SOURCES tests/standalone_clock_test.cpp)
  add_test(NAME standalone_clock COMMAND standalone_clock_test)
  # "System default" stays the default: plays silence through the real one.
  if(WIN32 OR APPLE)
    sonore_add_standalone(default_output_test SOURCES tests/default_output_test.cpp)
    add_test(NAME default_output COMMAND default_output_test)
  endif()
  # An ASIO interface with one input, one that says its rate, one switched off:
  # a stand-in driver, none need be installed.
  if(WIN32)
    sonore_add_standalone(asio_app_test SOURCES tests/asio_app_test.cpp)
    add_test(NAME asio_app COMMAND asio_app_test)
  endif()
  # A build that asks for a licence, on a machine that has none: nothing else
  # compiles one, and its standalone played as if it had been bought.
  sonore_add_standalone(licensed_build_test SOURCES tests/licensed_build_test.cpp)
  add_test(NAME licensed_build COMMAND licensed_build_test)
  add_test(NAME standalone_options
           COMMAND "${CMAKE_COMMAND}" "-DAPP=$<TARGET_FILE:SonoreSynthApp>"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/standalone_options.cmake")
  # The standalone's audio path on a fresh thread, as after a device switch,
  # under a counting operator new. The splitter has aux buses: the most scratch.
  add_executable(standalone_rt_test tests/standalone_rt_test.cpp)
  target_link_libraries(standalone_rt_test PRIVATE sonore_sdk)
  if(WIN32)
    target_link_libraries(standalone_rt_test PRIVATE ole32 shell32)
  elseif(UNIX AND NOT APPLE)
    target_link_libraries(standalone_rt_test PRIVATE dl Threads::Threads)
  endif()
  add_test(NAME standalone_rt COMMAND standalone_rt_test)
  # The output guard: a probe that emits NaN or infinity on demand, compiled
  # with the CLAP, VST3 and LV2 wrappers and the standalone into one binary
  # under a counting operator new -- and again with guardOutput = false, when
  # the NaN has to come through untouched. Each in a directory of its own:
  # both capture stderr to a file and run --verify, which writes its own.
  foreach(_guard output_guard output_guard_off)
    add_executable(${_guard}_test tests/output_guard_test.cpp)
    target_link_libraries(${_guard}_test PRIVATE sonore_sdk)
    target_include_directories(${_guard}_test PRIVATE
      "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
    if(WIN32)
      target_link_libraries(${_guard}_test PRIVATE ole32 shell32)
    elseif(UNIX AND NOT APPLE)
      target_link_libraries(${_guard}_test PRIVATE dl Threads::Threads)
    endif()
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${_guard}_run")
    add_test(NAME ${_guard} COMMAND ${_guard}_test
             WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/${_guard}_run")
  endforeach()
  target_compile_definitions(output_guard_off_test PRIVATE SONORE_TEST_GUARD_OFF=1)
  add_test(NAME standalone_unicode_path
           COMMAND "${CMAKE_COMMAND}" "-DAPP=$<TARGET_FILE:SonoreSaturatorApp>"
                   "-DDIR=${CMAKE_CURRENT_BINARY_DIR}"
                   -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/render_unicode.cmake")

  # LV2, judged like every other format: the BUILT bundle, driven by a host.
  sonore_add_lv2(SonoreDuckerLV2 SOURCES examples/ducker/plugin.cpp)
  sonore_add_lv2(SonoreSplitterLV2 SOURCES examples/splitter/plugin.cpp)
  sonore_add_lv2(SonoreArpLV2 SOURCES examples/arp/plugin.cpp)
  sonore_add_lv2(SonoreSamplerLV2 SOURCES examples/sampler/plugin.cpp)
  sonore_add_lv2(SonoreReverbLV2 SOURCES examples/reverb/plugin.cpp)
  # The probe as LV2 too: it is the one plugin that REPORTS what it was told,
  # which is the only way to prove lv2:freeWheeling reaches a DSP.
  sonore_add_lv2(SonoreGuiProbeLV2 SOURCES examples/guiprobe/plugin.cpp)

  add_executable(lv2_host_test tests/lv2_host_test.cpp)
  target_link_libraries(lv2_host_test PRIVATE sonore_sdk)
  target_include_directories(lv2_host_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(UNIX AND NOT APPLE)
    target_link_libraries(lv2_host_test PRIVATE dl)
  endif()
  add_test(NAME lv2_effect
           COMMAND lv2_host_test "$<TARGET_FILE_DIR:SonoreSaturatorLV2>/SonoreSaturatorLV2.lv2")
  add_test(NAME lv2_showcase
           COMMAND lv2_host_test "$<TARGET_FILE_DIR:SonoreShowcaseLV2>/SonoreShowcaseLV2.lv2")
  add_test(NAME lv2_instrument
           COMMAND lv2_host_test "$<TARGET_FILE_DIR:SonoreSynthLV2>/SonoreSynthLV2.lv2")
  add_test(NAME lv2_sidechain COMMAND lv2_host_test
                                      $<TARGET_FILE_DIR:SonoreDuckerLV2>/SonoreDuckerLV2.lv2
                                      --expect-sidechain)
  add_test(NAME lv2_aux_outs COMMAND lv2_host_test
                                     $<TARGET_FILE_DIR:SonoreSplitterLV2>/SonoreSplitterLV2.lv2
                                     --expect-aux-outs 2)
  add_test(NAME lv2_midi_out COMMAND lv2_host_test
                                     $<TARGET_FILE_DIR:SonoreArpLV2>/SonoreArpLV2.lv2
                                     --expect-midi-out)
  # And the same sound as the CLAP build of it.
  foreach(_plugin Saturator Ducker Splitter Reverb Synth Sampler Arp Showcase)
    add_test(NAME same_sound_lv2_${_plugin} COMMAND same_sound_test
             "${SONORE_PLUGIN_DIR}/Sonore${_plugin}.clap"
             "$<TARGET_FILE_DIR:Sonore${_plugin}LV2>/Sonore${_plugin}LV2.lv2")
  endforeach()
  # The LV2 interface, embedded in a real window and driven by a real message
  # loop -- the same shape as the CLAP and VST3 GUI bridge tests.
  add_executable(lv2_ui_test tests/lv2_ui_test.cpp)
  target_link_libraries(lv2_ui_test PRIVATE sonore_sdk)
  # On Windows without WebView2 the bundle has no interface, and says so.
  if(SONORE_GUI OR NOT WIN32)
    add_test(NAME lv2_ui_bridge COMMAND lv2_ui_test
                                        $<TARGET_FILE_DIR:SonoreGuiProbeLV2>/SonoreGuiProbeLV2.lv2)
  endif()

  # A plugin that is paid for asks for its code in every format, with a page of
  # its own and with a native editor. In a folder of its own: it is a demo, and
  # the tests that scan expect the same sound twice.
  if(SONORE_GUI AND (WIN32 OR APPLE OR (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND X11_FOUND)))
    add_executable(licensed_editor_test tests/licensed_editor_test.cpp)
    target_link_libraries(licensed_editor_test PRIVATE sonore_sdk)
    target_include_directories(licensed_editor_test PRIVATE
      "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
    set(_licensed_args)
    foreach(_kind Probe Native)
      set(_name SonoreLicensed${_kind})
      sonore_add_clap(${_name} SOURCES tests/licensed_probe.cpp)
      sonore_add_vst3(${_name}VST3 SOURCES tests/licensed_probe.cpp)
      set(_targets ${_name} ${_name}VST3)
      if(APPLE)
        sonore_add_au(${_name}AU SUBTYPE "Lic1" MANUFACTURER "SnTs" VENDOR "Sonorie"
          SOURCES tests/licensed_probe.cpp)
        list(APPEND _targets ${_name}AU)
      endif()
      # An LV2 interface is a page on Windows, whatever the plugin asked for,
      # and there is none on a Mac.
      if(NOT APPLE AND NOT (WIN32 AND _kind STREQUAL "Native"))
        sonore_add_lv2(${_name}LV2 SOURCES tests/licensed_probe.cpp)
        list(APPEND _targets ${_name}LV2)
      endif()
      set_target_properties(${_targets} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/licensed"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/licensed")
      if(_kind STREQUAL "Native")
        list(APPEND _licensed_args --native)
        foreach(_target ${_targets})
          target_compile_definitions(${_target} PRIVATE SONORE_PROBE_NATIVE)
        endforeach()
      endif()
      foreach(_target ${_targets})
        if(APPLE) # a host is pointed at the folder, where a plugin is one
          list(APPEND _licensed_args $<TARGET_BUNDLE_DIR:${_target}>)
        elseif(_target MATCHES "LV2$")
          list(APPEND _licensed_args $<TARGET_FILE_DIR:${_target}>/${_target}.lv2)
        else()
          list(APPEND _licensed_args $<TARGET_FILE:${_target}>)
        endif()
      endforeach()
      add_dependencies(licensed_editor_test ${_targets})
    endforeach()
    if(APPLE)
      target_link_libraries(licensed_editor_test PRIVATE "-framework AudioToolbox"
        "-framework CoreFoundation" "-framework AppKit" objc)
    elseif(UNIX)
      target_link_libraries(licensed_editor_test PRIVATE ${X11_X11_LIB} ${CMAKE_DL_LIBS})
      target_include_directories(licensed_editor_test PRIVATE ${X11_X11_INCLUDE_PATH})
    endif()
    add_test(NAME licensed_editor COMMAND licensed_editor_test ${_licensed_args})
  endif()

  add_test(NAME lv2_freewheel COMMAND lv2_host_test
                                      $<TARGET_FILE_DIR:SonoreGuiProbeLV2>/SonoreGuiProbeLV2.lv2
                                      --expect-probe)

  # Effects that are ONLY one width -- mono, quad and 5.1 -- because every example
  # is stereo-capable and the port wiring had only ever run at two. At width
  # 1 the output port was mistaken for a right input and never connected.
  foreach(_w 1 4 6)
    sonore_add_lv2(SonoreWidth${_w}LV2 SOURCES tests/width_fixture.cpp)
    target_compile_definitions(SonoreWidth${_w}LV2 PRIVATE SONORE_FIXTURE_WIDTH=${_w})
    target_compile_definitions(SonoreWidth${_w}LV2_ttlgen PRIVATE SONORE_FIXTURE_WIDTH=${_w})
    add_test(NAME lv2_width_${_w} COMMAND lv2_host_test
             "$<TARGET_FILE_DIR:SonoreWidth${_w}LV2>/SonoreWidth${_w}LV2.lv2" --expect-width ${_w})
  endforeach()

  # An EFFECT that reads MIDI -- a note gate -- must get a MIDI input in LV2
  # as it does in CLAP and VST3, or it never hears the note that opens it.
  sonore_add_lv2(SonoreMidiGateLV2 SOURCES tests/midi_effect_fixture.cpp)
  # The LV2 worker against the host's thread, and two responses queued: the
  # wrapper compiled in, so the interface state it ends on can be read.
  add_executable(lv2_worker_test tests/lv2_worker_test.cpp)
  target_link_libraries(lv2_worker_test PRIVATE sonore_sdk)
  target_include_directories(lv2_worker_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(UNIX)
    target_link_libraries(lv2_worker_test PRIVATE Threads::Threads)
  endif()
  add_test(NAME lv2_worker COMMAND lv2_worker_test)
  # The same the other way round: host.h telling a plugin where the song is,
  # in each format, and an LV2 plugin that is not ours.
  sonore_add_clap(SonoreTransportFixture SOURCES tests/transport_fixture.cpp)
  sonore_add_vst3(SonoreTransportFixtureVST3 SOURCES tests/transport_fixture.cpp)
  sonore_add_lv2(SonoreTransportFixtureLV2 SOURCES tests/transport_fixture.cpp)
  # Out of the folder fuzz_hosted scans: what it puts out is numbers, not sound.
  set_target_properties(SonoreTransportFixture SonoreTransportFixtureVST3 SonoreTransportFixtureLV2 PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  set(_lv2_time_bundle "${CMAKE_CURRENT_BINARY_DIR}/fixtures/SonoreTimeFixture.lv2")
  add_library(SonoreTimeFixture MODULE tests/lv2_time_fixture.cpp)
  target_compile_features(SonoreTimeFixture PRIVATE cxx_std_17)
  target_include_directories(SonoreTimeFixture PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  set_target_properties(SonoreTimeFixture PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY "$<1:${_lv2_time_bundle}>")
  _sonore_plugin_exports(SonoreTimeFixture lv2_descriptor)
  file(GENERATE OUTPUT "${_lv2_time_bundle}/manifest.ttl" CONTENT
"@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix rdfs: <http://www.w3.org/2000/01/rdf-schema#> .
<urn:sonore:test:lv2-time> a lv2:Plugin ;
  lv2:binary <$<TARGET_FILE_NAME:SonoreTimeFixture>> ;
  rdfs:seeAlso <time.ttl> .
")
  file(WRITE "${_lv2_time_bundle}/time.ttl"
"@prefix lv2: <http://lv2plug.in/ns/lv2core#> .
@prefix atom: <http://lv2plug.in/ns/ext/atom#> .
@prefix doap: <http://usefulinc.com/ns/doap#> .
<urn:sonore:test:lv2-time> a lv2:Plugin ;
  doap:name \"Sonore LV2 Time Fixture\" ;
  lv2:port [ a atom:AtomPort , lv2:InputPort ; lv2:index 0 ; lv2:symbol \"events\" ; lv2:name \"Events\" ;
      atom:bufferType atom:Sequence ;
      atom:supports <http://lv2plug.in/ns/ext/midi#MidiEvent> , <http://lv2plug.in/ns/ext/time#Position> ] ,
    [ a lv2:AudioPort , lv2:OutputPort ; lv2:index 1 ; lv2:symbol \"out\" ; lv2:name \"Out\" ] .
")
  add_executable(host_transport_test tests/host_transport_test.cpp)
  target_link_libraries(host_transport_test PRIVATE sonore_sdk)
  target_include_directories(host_transport_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_transport_test PRIVATE dl)
  endif()
  add_dependencies(host_transport_test SonoreTransportFixture SonoreTransportFixtureVST3
    SonoreTransportFixtureLV2 SonoreTimeFixture)
  # On a Mac a plugin is its bundle, and TARGET_FILE is the binary inside it.
  set(_as_hosted FILE)
  if(APPLE)
    set(_as_hosted BUNDLE_DIR)
  endif()
  add_test(NAME host_transport COMMAND host_transport_test
           "$<TARGET_${_as_hosted}:SonoreTransportFixture>" "$<TARGET_${_as_hosted}:SonoreTransportFixtureVST3>"
           "$<TARGET_FILE_DIR:SonoreTransportFixtureLV2>/SonoreTransportFixtureLV2.lv2"
           "${_lv2_time_bundle}")
  # A parameter moved within a block, in each format.
  sonore_add_clap(SonoreAutomationFixture SOURCES tests/automation_fixture.cpp)
  sonore_add_vst3(SonoreAutomationFixtureVST3 SOURCES tests/automation_fixture.cpp)
  sonore_add_lv2(SonoreAutomationFixtureLV2 SOURCES tests/automation_fixture.cpp)
  # Out of the folder fuzz_hosted scans: what it puts out is numbers, not sound.
  set_target_properties(SonoreAutomationFixture SonoreAutomationFixtureVST3 SonoreAutomationFixtureLV2 PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_executable(host_automation_test tests/host_automation_test.cpp)
  target_link_libraries(host_automation_test PRIVATE sonore_sdk)
  target_include_directories(host_automation_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_automation_test PRIVATE dl)
  endif()
  add_dependencies(host_automation_test SonoreAutomationFixture SonoreAutomationFixtureVST3
    SonoreAutomationFixtureLV2 ladspa_gain_plugin)
  add_test(NAME host_automation COMMAND host_automation_test
           "$<TARGET_${_as_hosted}:SonoreAutomationFixture>" "$<TARGET_${_as_hosted}:SonoreAutomationFixtureVST3>"
           "$<TARGET_FILE_DIR:SonoreAutomationFixtureLV2>/SonoreAutomationFixtureLV2.lv2"
           "$<TARGET_FILE:ladspa_gain_plugin>")
  # What was set is what is saved, whenever that is.
  add_executable(host_state_test tests/host_state_test.cpp)
  target_link_libraries(host_state_test PRIVATE sonore_sdk Threads::Threads)
  target_include_directories(host_state_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_state_test PRIVATE dl)
  endif()
  add_dependencies(host_state_test SonoreAutomationFixture SonoreAutomationFixtureVST3
    SonoreAutomationFixtureLV2 SonoreSaturator SonoreSaturatorVST3 SonoreSaturatorLV2)
  add_test(NAME host_state COMMAND host_state_test
           "$<TARGET_${_as_hosted}:SonoreAutomationFixture>" "$<TARGET_${_as_hosted}:SonoreAutomationFixtureVST3>"
           "$<TARGET_FILE_DIR:SonoreAutomationFixtureLV2>/SonoreAutomationFixtureLV2.lv2"
           "$<TARGET_${_as_hosted}:SonoreSaturator>" "$<TARGET_${_as_hosted}:SonoreSaturatorVST3>"
           "$<TARGET_FILE_DIR:SonoreSaturatorLV2>/SonoreSaturatorLV2.lv2")
  # A hosted plugin's sidechain and its extra outputs, in each format.
  sonore_add_clap(SonoreBusEchoFixture SOURCES tests/bus_echo_fixture.cpp)
  sonore_add_vst3(SonoreBusEchoFixtureVST3 SOURCES tests/bus_echo_fixture.cpp)
  sonore_add_lv2(SonoreBusEchoFixtureLV2 SOURCES tests/bus_echo_fixture.cpp)
  # Out of the folder fuzz_hosted scans: what it puts out is numbers, not sound.
  set_target_properties(SonoreBusEchoFixture SonoreBusEchoFixtureVST3 SonoreBusEchoFixtureLV2 PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
  add_executable(host_side_bus_test tests/host_side_bus_test.cpp)
  target_link_libraries(host_side_bus_test PRIVATE sonore_sdk)
  target_include_directories(host_side_bus_test PRIVATE
    "${SONORE_SDK_DIR}/third_party/lv2/include" "${SONORE_SDK_DIR}/third_party/vst3")
  if(UNIX AND NOT APPLE)
    target_link_libraries(host_side_bus_test PRIVATE dl)
  endif()
  add_dependencies(host_side_bus_test SonoreBusEchoFixture SonoreBusEchoFixtureVST3
    SonoreBusEchoFixtureLV2)
  add_test(NAME host_side_bus COMMAND host_side_bus_test
           "$<TARGET_${_as_hosted}:SonoreBusEchoFixture>" "$<TARGET_${_as_hosted}:SonoreBusEchoFixtureVST3>"
           "$<TARGET_FILE_DIR:SonoreBusEchoFixtureLV2>/SonoreBusEchoFixtureLV2.lv2")
  # The host's timeline into a DSP that takes the transport: time:Position.
  add_executable(lv2_transport_test tests/lv2_transport_test.cpp)
  target_link_libraries(lv2_transport_test PRIVATE sonore_sdk)
  target_include_directories(lv2_transport_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME lv2_transport COMMAND lv2_transport_test)
  # Note times at and past the end of a run, sliced and not.
  add_executable(lv2_events_test tests/lv2_events_test.cpp)
  target_link_libraries(lv2_events_test PRIVATE sonore_sdk)
  target_include_directories(lv2_events_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME lv2_events COMMAND lv2_events_test)
  # The bypass's dry path when the latency moves while running.
  add_executable(lv2_bypass_test tests/lv2_bypass_test.cpp)
  target_link_libraries(lv2_bypass_test PRIVATE sonore_sdk)
  target_include_directories(lv2_bypass_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME lv2_bypass COMMAND lv2_bypass_test)
  # A page's half of an LV2 interface, with no window.
  add_executable(lv2_page_test tests/lv2_page_test.cpp)
  target_link_libraries(lv2_page_test PRIVATE sonore_sdk)
  target_include_directories(lv2_page_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(UNIX)
    target_link_libraries(lv2_page_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
  endif()
  add_test(NAME lv2_page COMMAND lv2_page_test)
  # Inputs a host put in the memory of outputs, which LV2 lets it.
  add_executable(lv2_shared_buffers_test tests/lv2_shared_buffers_test.cpp)
  target_link_libraries(lv2_shared_buffers_test PRIVATE sonore_sdk)
  target_include_directories(lv2_shared_buffers_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME lv2_shared_buffers COMMAND lv2_shared_buffers_test)
  # A session opened where the sample's folder is not.
  add_executable(lv2_state_files_test tests/lv2_state_files_test.cpp)
  target_link_libraries(lv2_state_files_test PRIVATE sonore_sdk)
  target_include_directories(lv2_state_files_test PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  add_test(NAME lv2_state_files COMMAND lv2_state_files_test)
  add_test(NAME lv2_midi_effect COMMAND lv2_host_test
           "$<TARGET_FILE_DIR:SonoreMidiGateLV2>/SonoreMidiGateLV2.lv2" --expect-midi-in)

  # The GUI probe's page drives a parameter on load, so this test fails unless
  # the ENTIRE bridge works: a silently blank webview passes every contract
  # check but not this one. Windows here, and Linux below on an X server.
  if(SONORE_GUI AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND X11_FOUND)
    # In a folder of its own: the tests that scan are counting examples.
    sonore_add_clap(SonoreWebProbe SOURCES examples/guiprobe/plugin.cpp)
    sonore_add_vst3(SonoreWebProbeVST3 SOURCES examples/guiprobe/plugin.cpp)
    sonore_add_lv2(SonoreWebProbeLV2 SOURCES examples/guiprobe/plugin.cpp)
    set_target_properties(SonoreWebProbe SonoreWebProbeVST3 SonoreWebProbeLV2 PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/web"
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/web")
    add_executable(web_editor_x11_test tests/web_editor_x11_test.cpp)
    target_link_libraries(web_editor_x11_test PRIVATE sonore_sdk ${X11_X11_LIB} ${CMAKE_DL_LIBS})
    target_include_directories(web_editor_x11_test PRIVATE ${X11_X11_INCLUDE_PATH}
      "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
    add_test(NAME web_editor_x11 COMMAND web_editor_x11_test
             $<TARGET_FILE:SonoreWebProbe> $<TARGET_FILE:SonoreWebProbeVST3>
             $<TARGET_FILE_DIR:SonoreWebProbeLV2>/SonoreWebProbeLV2.lv2
             $<TARGET_FILE:SonoreWebFolderOne> $<TARGET_FILE:SonoreWebFolderTwo>)
    # Two plugins whose page is a folder, for one host to open both.
    foreach(_n One Two)
      sonore_add_clap(SonoreWebFolder${_n} SOURCES tests/web_folder_fixture.cpp)
      sonore_add_ui(SonoreWebFolder${_n} DIR tests/data/ui_served ENTRY index.html)
      set_target_properties(SonoreWebFolder${_n} PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/web")
    endforeach()
    target_compile_definitions(SonoreWebFolderTwo PRIVATE SONORE_TEST_SECOND=1)
    # And the page a program of its own shows.
    sonore_add_standalone(standalone_page_x11_test SOURCES tests/standalone_page_x11_test.cpp)
    target_link_libraries(standalone_page_x11_test PRIVATE ${X11_X11_LIB})
    target_include_directories(standalone_page_x11_test PRIVATE ${X11_X11_INCLUDE_PATH})
    add_test(NAME standalone_page COMMAND standalone_page_x11_test)
  endif()
  if(SONORE_GUI AND WIN32)
    sonore_add_clap(SonoreGuiProbe SOURCES examples/guiprobe/plugin.cpp)
    add_test(NAME clap_gui_bridge
             COMMAND clap_host_test $<TARGET_FILE:SonoreGuiProbe> --expect-bridge)

    # The same proof for VST3: the editor attaches to a real window, the page
    # drives a parameter, and the host hears about it through IComponentHandler.
    sonore_add_vst3(SonoreGuiProbeVST3 SOURCES examples/guiprobe/plugin.cpp)
    add_test(NAME vst3_gui_bridge
             COMMAND vst3_host_test $<TARGET_FILE:SonoreGuiProbeVST3> --expect-bridge)

    # A page that is a FOLDER (sonore_add_ui), through the whole helper:
    # sonore_add_plugin's UI_DIR/UI_ENTRY, the generated tables, the
    # registration in the wrapper and WebView2 serving them. The page checks
    # its modules, its bytes and WebGL2 before it moves the parameter.
    sonore_add_plugin(SonoreUiFolderProbe SOURCES tests/ui_folder_fixture.cpp
      CLAP SonoreUiFolderProbe
      UI_DIR tests/data/ui_folder UI_ENTRY index.html)
    add_test(NAME clap_ui_folder
             COMMAND clap_host_test $<TARGET_FILE:SonoreUiFolderProbe> --expect-web-editor
                     --expect-page-sets 0=0.777)

    # Photographs a built plugin's real interface. Not a ctest: it needs a
    # desktop session, and its output is for a human to look at.
    add_executable(gui_shot tests/gui_shot.cpp)
    target_link_libraries(gui_shot PRIVATE sonore_sdk)

    # The webview resource-usage instrument. Like simd_bench it is NOT a
    # ctest: memory numbers on shared CI hardware are noise with a pass mark.
    # Run it by hand, before and after a change, against the built .claps:
    #   webview_bench Release/SonoreSaturator.clap Release/SonoreGuiProbe.clap 6
    add_executable(webview_bench tests/webview_bench.cpp)
    target_link_libraries(webview_bench PRIVATE sonore_sdk psapi)
  endif()

  # The native UI's window, driven with real Win32 messages.
  #
  # A ctest, unlike gui_shot: it creates its window WITHOUT WS_VISIBLE and
  # posts its own input, so it needs no desktop session and nothing appears on
  # screen. Everything else about the native UI is arithmetic and lives in
  # sdk_tests; this is the part where only the operating system can say
  # whether it works -- and the first run proved it, by catching a release
  # order that cancelled every click before its mouse-up arrived.
  #
  # WIN32-guarded, and it has to be: it includes window_win32.h, which #errors
  # on anything else, and it links gdi32/user32/shell32. It sat outside the
  # guard above and so was declared on every platform -- which nothing noticed
  # while Linux CI was not running.
  if(WIN32)
    add_executable(native_window_test tests/native_window_test.cpp)
    target_link_libraries(native_window_test PRIVATE sonore_sdk gdi32 user32 shell32)
    add_test(NAME native_window COMMAND native_window_test)
  endif()

  # Its mirror on a Mac: AppKit's own events, handed to a view in a window that
  # is never put on the screen. It skips loudly where there is no desktop.
  if(APPLE AND NOT IOS)
    add_executable(cocoa_window_test tests/cocoa_window_test.cpp)
    target_link_libraries(cocoa_window_test PRIVATE sonore_sdk "-framework Cocoa")
    add_test(NAME cocoa_window COMMAND cocoa_window_test)
    add_executable(opengl_mac_test tests/opengl_mac_test.cpp)
    target_link_libraries(opengl_mac_test PRIVATE sonore_sdk "-framework Cocoa")
    add_test(NAME opengl_mac COMMAND opengl_mac_test)
    add_executable(nsview_embed_test tests/nsview_embed_test.cpp)
    target_link_libraries(nsview_embed_test PRIVATE sonore_sdk "-framework Cocoa")
    add_test(NAME nsview_embed COMMAND nsview_embed_test)
    add_executable(desktop_window_cocoa_test tests/desktop_window_cocoa_test.cpp)
    target_link_libraries(desktop_window_cocoa_test PRIVATE sonore_sdk "-framework Cocoa")
    add_test(NAME desktop_window_cocoa COMMAND desktop_window_cocoa_test)
    # A bundle, since only one has notifications.
    add_executable(tray_cocoa_test MACOSX_BUNDLE tests/tray_cocoa_test.cpp)
    set_target_properties(tray_cocoa_test PROPERTIES
      MACOSX_BUNDLE_GUI_IDENTIFIER com.sonore.test.tray MACOSX_BUNDLE_BUNDLE_NAME SonoreTrayTest)
    target_link_libraries(tray_cocoa_test PRIVATE sonore_sdk "-framework Cocoa")
    add_test(NAME tray_cocoa COMMAND tray_cocoa_test)
  endif()

  # ── Warning-clean at the level a seller's project may build at ────────────
  #
  # The SDK is headers compiled inside the USER's translation units, under the
  # user's warning flags. At /W4 the standalone used to emit 108 warnings --
  # 105 from the vendored codecs, 3 of the SDK's own -- so a project built
  # with /WX could not compile its standalone at all. These two objects are the
  # synth compiled as every plugin format and as a standalone, at /W4 /WX:
  # a warning anywhere in what they reach fails the build. MSVC proper only,
  # because that is the compiler this was measured against.
  if(MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_library(sonore_w4_plugin OBJECT examples/synth/plugin.cpp)
    target_link_libraries(sonore_w4_plugin PRIVATE sonore_sdk)
    target_compile_definitions(sonore_w4_plugin PRIVATE SONORE_BUILD_VST3=1 SONORE_BUILD_LV2=1)
    target_include_directories(sonore_w4_plugin PRIVATE
      "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
    target_compile_options(sonore_w4_plugin PRIVATE /W4 /WX)

    add_library(sonore_w4_standalone OBJECT examples/synth/plugin.cpp)
    target_link_libraries(sonore_w4_standalone PRIVATE sonore_sdk)
    target_compile_definitions(sonore_w4_standalone PRIVATE SONORE_BUILD_STANDALONE=1)
    target_compile_options(sonore_w4_standalone PRIVATE /W4 /WX)

    # The two examples built from the newer pieces: the showcase as every
    # plugin format, and the player application.
    add_library(sonore_w4_showcase OBJECT examples/showcase/plugin.cpp)
    target_link_libraries(sonore_w4_showcase PRIVATE sonore_sdk)
    target_compile_definitions(sonore_w4_showcase PRIVATE SONORE_BUILD_VST3=1 SONORE_BUILD_LV2=1)
    target_include_directories(sonore_w4_showcase PRIVATE
      "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
    target_compile_options(sonore_w4_showcase PRIVATE /W4 /WX)
    add_library(sonore_w4_player OBJECT examples/player/main.cpp)
    target_link_libraries(sonore_w4_player PRIVATE sonore_sdk)
    target_compile_options(sonore_w4_player PRIVATE /W4 /WX)

    # And a HOST: host.h, the graph and the plugin cache, with VST3 and LV2
    # hosting compiled in. Neither object above reaches them.
    add_library(sonore_w4_host OBJECT tests/host_w4.cpp)
    target_link_libraries(sonore_w4_host PRIVATE sonore_sdk)
    sonore_enable_hosting(sonore_w4_host)
    target_compile_options(sonore_w4_host PRIVATE /W4 /WX)

    # The same at /sdl and without _CRT_SECURE_NO_WARNINGS, which the target
    # defines for its users and which hid the SDK's own C4996s from these.
    add_library(sonore_sdl_plugin OBJECT tests/sdl_w4_test.cpp)
    target_link_libraries(sonore_sdl_plugin PRIVATE sonore_sdk)
    target_compile_definitions(sonore_sdl_plugin PRIVATE SONORE_BUILD_VST3=1 SONORE_BUILD_LV2=1)
    target_include_directories(sonore_sdl_plugin PRIVATE
      "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
    target_compile_options(sonore_sdl_plugin PRIVATE /W4 /WX /sdl)

    add_library(sonore_sdl_standalone OBJECT tests/sdl_w4_test.cpp)
    target_link_libraries(sonore_sdl_standalone PRIVATE sonore_sdk)
    target_compile_definitions(sonore_sdl_standalone PRIVATE SONORE_BUILD_STANDALONE=1)
    target_compile_options(sonore_sdl_standalone PRIVATE /W4 /WX /sdl)
  endif()

  # ── Tests that measure the machine, run alone ─────────────────────────────
  #
  # These count callbacks against the display, handles across editor opens,
  # reads against a writer flat out, and wait on real devices and WebView2
  # pages. Each waits for what it checks, but a run at ctest -j beside other
  # tests starved them of the CPU they were measuring and failed them while
  # alone they passed every time: RUN_SERIAL keeps ctest from starting
  # anything else beside them.
  foreach(_serial audio_sources gui_infra modules editor_soak editor_reload lv2_ui_bridge wasapi_lost
                  video_device_lost
                  licence_overlay licensed_editor webview_page webview_crash webview_fallback
                  # These share one X screen, and a window over another is in
                  # its picture and takes its clicks.
                  clap_x11_editor clap_editor_clock vst3_x11_editor host_x11_editor lv2_x11_ui xembed x11_window desktop_window_x11)
    if(TEST ${_serial})
      set_tests_properties(${_serial} PROPERTIES RUN_SERIAL TRUE)
    endif()
  endforeach()
  # These open windows on that screen too, and only need to take turns: what
  # else runs beside them has none.
  # midi_stack writes to the machine's first MIDI port, which on a Mac is the
  # one core_midi has just made and is reading.
  foreach(_midi midi_stack core_midi)
    if(TEST ${_midi})
      set_tests_properties(${_midi} PROPERTIES RESOURCE_LOCK midi)
    endif()
  endforeach()
  foreach(_windowed web_editor_x11 opengl page_presets standalone_editor standalone_page)
    if(TEST ${_windowed})
      set_tests_properties(${_windowed} PROPERTIES RESOURCE_LOCK screen)
    endif()
  endforeach()
endif()

# The demo executable and the ASIO probe are SDK-internal, like the examples and
# tests above -- a plugin that add_subdirectory()'s the SDK must never build them
# (their sources aren't even vendored into an export). So they live under the
# same top-level guard: they exist only when the SDK is the project being built.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND NOT SONORE_MOBILE)
  # The native UI, rendered to a file so a person can LOOK at it.
  #
  # Not a test and deliberately not one: every rule the widgets follow is
  # asserted in sdk_tests against pixels, and no assertion answers "does this
  # look like something a musician would open". That question needs eyes, and
  # eyes need an image.
  add_executable(gfx_demo tests/gfx_demo.cpp)
  target_link_libraries(gfx_demo PRIVATE sonore_sdk)

  # ASIO, which only exists on Windows and only matters for the standalone.
  #
  # A ctest rather than a tool, and one that PASSES on a machine with no ASIO
  # drivers: enumerating zero of them is a correct answer, and a test that
  # failed there would fail on every CI runner and teach people to ignore it.
  if(WIN32)
    add_executable(asio_probe tests/asio_probe.cpp)
    target_link_libraries(asio_probe PRIVATE sonore_sdk ole32)
    add_test(NAME asio_drivers COMMAND asio_probe)
  endif()
endif()

# ── Installing ───────────────────────────────────────────────────────────────
# Only when this is the top-level project: a consumer that add_subdirectory()s
# the SDK has its own install rules and should not inherit ours. What gets
# installed is what a header-only library is -- the headers, the vendored
# format headers, the CMake helpers -- plus an exported target, so that
#
#   find_package(SonoreSDK 1.0 REQUIRED)
#   target_link_libraries(myplugin PRIVATE SonoreSDK::sonore_sdk)
#
# works from a build that never saw this source tree. Until now the only way
# to use the SDK was a git checkout beside your own code, which is how the
# build farm uses it and is not how a stranger expects a library to arrive.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  include(CMakePackageConfigHelpers)
  install(TARGETS sonore_sdk EXPORT SonoreSDKTargets)
  install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
  install(DIRECTORY third_party/clap/include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
  # The helpers reach these as ${SONORE_SDK_DIR}/third_party/<x> and
  # ${SONORE_SDK_DIR}/cmake/<y>, so they are installed under those names.
  # install(DIRECTORY) keeps only a path's LAST component: listing
  # third_party/vst3 with DESTINATION share/SonoreSDK lands at
  # share/SonoreSDK/vst3, and the first consumer build could not find
  # vst3_c_api.h. The CLAP built, which is how it nearly shipped.
  install(DIRECTORY third_party/lv2 third_party/vst3
          DESTINATION "${CMAKE_INSTALL_DATADIR}/SonoreSDK/third_party")
  # The two codecs audiofile_codecs.h compiles in. Not under share/: they are
  # #included by a header, so they go where that header can find them --
  # beside it, which is the second of the two paths it tries. Left out, the
  # installed SDK built a .clap and failed on the first standalone.
  install(FILES third_party/minimp3.h third_party/stb_vorbis.c
          DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/sonore/third_party")
  install(DIRECTORY cmake DESTINATION "${CMAKE_INSTALL_DATADIR}/SonoreSDK")
  install(DIRECTORY android DESTINATION "${CMAKE_INSTALL_DATADIR}/SonoreSDK")
  install(EXPORT SonoreSDKTargets
          NAMESPACE SonoreSDK::
          DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/SonoreSDK")
  # ARCH_INDEPENDENT: there is no binary in the package, so the pointer size
  # of whatever configured the install is no business of the project finding
  # it. Without it the version file recorded that size, and an SDK installed
  # from the usual 64-bit configure turned away a 32-bit project -- an x86
  # plugin, -A Win32 -- with "considered but not accepted: version: 1.0.0
  # (64bit)" and nothing else to go on.
  write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/SonoreSDKConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
    ARCH_INDEPENDENT)
  set(SONORE_DATA_DIR "${CMAKE_INSTALL_DATADIR}/SonoreSDK")
  configure_package_config_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/SonoreSDKConfig.cmake.in"
                                "${CMAKE_CURRENT_BINARY_DIR}/SonoreSDKConfig.cmake"
                                INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/SonoreSDK"
                                PATH_VARS SONORE_DATA_DIR)
  # The licences travel with what they cover: the SDK's own, the notices for
  # what it vendors, and CLAP's MIT licence for the headers installed beside
  # ours. An installed prefix carried the CLAP headers and none of these.
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/../LICENSE" "${CMAKE_CURRENT_SOURCE_DIR}/../NOTICE"
                "${CMAKE_CURRENT_SOURCE_DIR}/../THIRD_PARTY_NOTICES.md"
          DESTINATION "${CMAKE_INSTALL_DATADIR}/SonoreSDK")
  install(FILES third_party/clap/LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/SonoreSDK/third_party/clap")
  install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/SonoreSDKConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/SonoreSDKConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/SonoreSDK")
endif()
