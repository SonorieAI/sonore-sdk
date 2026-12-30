# Sonore SDK: the sonore_add_* helpers.
#
# One file, included from two places: the SDK's own CMakeLists.txt when the
# framework is built from its source tree, and SonoreSDKConfig.cmake when it
# arrives through find_package() from an installed prefix. The functions do not
# know which; they reach the format headers and the plist template through
# SONORE_SDK_DIR, which each includer sets to wherever those files are.
#
# Nothing in here may refer to CMAKE_CURRENT_SOURCE_DIR: from a Config file
# that is the CONSUMER's directory, and a helper that reads it would compile a
# stranger's tree looking for our plist template.

# ── An argument no helper takes ──────────────────────────────────────────────
# cmake_parse_arguments() keeps a word it does not know to itself, so a
# misspelt AU_MANUFACTURER built the Audio Unit under Sonorie's code, and a
# VERSION from a variable that was never set built 1.0.0. Called right after
# the parse, and before a helper returns for the wrong system, so that the
# mistake is an error where the project is written and not first on a Mac.
# (A word straight after SOURCES' files is one more file to CMake, which then
# says it cannot find it.)
function(_sonore_check_args HELPER TARGET)
  if(DEFINED ARG_UNPARSED_ARGUMENTS)
    string(REPLACE ";" " " _words "${ARG_UNPARSED_ARGUMENTS}")
    message(FATAL_ERROR "${HELPER}(${TARGET}): does not know: ${_words}")
  endif()
  if(DEFINED ARG_KEYWORDS_MISSING_VALUES)
    string(REPLACE ";" ", " _words "${ARG_KEYWORDS_MISSING_VALUES}")
    message(FATAL_ERROR "${HELPER}(${TARGET}): no value given for ${_words}")
  endif()
endfunction()

# ── The export table, decided by the linker rather than left to visibility ──
#
# -fvisibility=hidden hides OUR symbols. It does not hide libstdc++'s: the
# standard library marks its own templates default-visibility, so every plugin
# built with gcc still exported std::vector<float>::_M_fill_assign and the
# typeinfo of shared_ptr's control block -- tests/exports_test.cpp read them
# back out of every Linux binary. Two plugins in one host resolving each
# other's instantiations is harmless until one of them was built against a
# different libstdc++, and then it is not. A version script (a symbol list on
# macOS) makes the format's entry points the ONLY exports.
#
# EACH TARGET GETS ITS OWN LIST, and that is not tidiness. One shared list
# naming every format's entry points was written here on the belief that "a
# name in the list that a binary does not define is simply ignored". That is
# true of Apple's linker -- which is why macOS CI stayed green -- and FALSE of
# the cctools ld64 the osxcross cross-builder uses, where a listed name the
# object file does not define is a hard error:
#
#   Undefined symbols for architecture arm64:
#     "_GetPluginFactory", referenced from:
#        -exported_symbol[s_list] command line option
#
# So the first macOS build the farm ever ran failed to LINK the CLAP and the
# VST3 of a plugin that had compiled cleanly. A list must name exactly what
# its target defines, and the caller passes them because the caller is the
# format helper that knows. (The GNU version script does tolerate absent
# names, but there is no reason for the two branches to mean different
# things.) The file is per-target too: several formats share one binary dir.
#
# Its path goes to the linker with -Xlinker: -Wl, and CMake's LINKER: cut what
# follows at every comma, so a project in "Plugins, 2026" did not link.
function(_sonore_plugin_exports TARGET)
  if(NOT ARGN)
    message(FATAL_ERROR "_sonore_plugin_exports(${TARGET}): name the entry points")
  endif()
  if(APPLE)
    set(_list "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_exports.txt")
    set(_txt "")
    foreach(_s IN LISTS ARGN)
      string(APPEND _txt "_${_s}\n")
    endforeach()
    file(WRITE "${_list}" "${_txt}")
    string(REGEX REPLACE "([\\\"])" "\\\\\\1" _list "${_list}")
    target_link_options(${TARGET} PRIVATE "SHELL:-Xlinker -exported_symbols_list -Xlinker \"${_list}\"")
  elseif(UNIX)
    set(_map "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}_exports.map")
    string(JOIN "; " _globals ${ARGN})
    file(WRITE "${_map}" "{ global: ${_globals}; local: *; };\n")
    string(REGEX REPLACE "([\\\"])" "\\\\\\1" _map "${_map}")
    target_link_options(${TARGET} PRIVATE "SHELL:-Xlinker \"--version-script=${_map}\"")
  endif()
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # EVAL, as a deferred call reads its variables when it runs, not here.
    cmake_language(EVAL CODE
      "cmake_language(DEFER DIRECTORY [[${CMAKE_SOURCE_DIR}]] CALL _sonore_refuse_undefined [[${TARGET}]])")
  endif()
endfunction()

# ── A function that nothing defines is an error of the link ──────────────────
# Windows and macOS refuse such a module, and GNU ld makes it: the program that
# loads it may have the function. No host does. A source file left out of
# SOURCES built without a word, passed the project's own ctest, which compiles
# the source again, and gave a CLAP and a VST3 that no host loads. On Linux
# alone: the BSDs leave `environ` to the program.
#
# Not where the project asks for the opposite (-Wl,-z,undefs), nor with a
# sanitizer or its -fsanitize-coverage, as clang does not put its runtime in a
# library but in the program. Either can be set after the helper ran, on the
# plugin, on what it links, or for a folder in CMAKE_CXX_FLAGS, so this looks
# when the whole project is read. CXX="clang++ -fsanitize=address" is in ARG1.
function(_sonore_refuse_undefined TARGET)
  set(_next ${TARGET})
  set(_seen)
  while(NOT _next STREQUAL "")
    list(POP_FRONT _next _t)
    list(APPEND _seen ${_t})
    get_target_property(_folder ${_t} SOURCE_DIR)
    set(_flags)
    foreach(_v CXX_COMPILER_ARG1 CXX_FLAGS C_FLAGS MODULE_LINKER_FLAGS)
      get_directory_property(_is DIRECTORY "${_folder}" DEFINITION CMAKE_${_v})
      string(APPEND _flags " ${_is}")
      foreach(_config IN LISTS CMAKE_BUILD_TYPE CMAKE_CONFIGURATION_TYPES)
        string(TOUPPER "${_config}" _config)
        get_directory_property(_is DIRECTORY "${_folder}" DEFINITION CMAKE_${_v}_${_config})
        string(APPEND _flags " ${_is}")
      endforeach()
    endforeach()
    foreach(_p COMPILE_OPTIONS LINK_OPTIONS INTERFACE_COMPILE_OPTIONS INTERFACE_LINK_OPTIONS COMPILE_FLAGS LINK_FLAGS)
      get_target_property(_is ${_t} ${_p})
      string(APPEND _flags " ${_is}")
    endforeach()
    if(_flags MATCHES "-fsanitize(=|-coverage=)|undefs|unresolved-symbols")
      return()
    endif()
    # Every target its libraries name, in an expression too.
    get_target_property(_links ${_t} LINK_LIBRARIES)
    get_target_property(_is ${_t} INTERFACE_LINK_LIBRARIES)
    string(REGEX MATCHALL "([A-Za-z0-9_.+-]|::)+" _links "${_links};${_is}")
    foreach(_l IN LISTS _links)
      if(TARGET ${_l} AND NOT _l IN_LIST _seen AND NOT _l IN_LIST _next)
        list(APPEND _next ${_l})
      endif()
    endforeach()
  endwhile()
  target_link_options(${TARGET} PRIVATE -Wl,-z,defs)
endfunction()

# ── One compile, several bundles ─────────────────────────────────────────────
# Each sonore_add_<format>() compiles the plugin source again: the wrappers
# are templates over the DSP, so every format is a full instantiation of the
# same ~25 seconds. Measured on the build farm, a translation unit holding
# CLAP+VST3+AU costs 12% more than one holding a single format -- so
# compiling ONCE with every format defined and linking that object into each
# bundle costs a third of three compiles, and that CPU is what a queue of
# builds competes for. A module built this way carries the other formats'
# code -- on Linux and macOS unexported and unreachable behind the same export
# list the single-format helper writes; on Windows, where there is no list,
# exported too (a .clap also answering GetPluginFactory, which no CLAP host
# asks for). The helpers take OBJECTS <object-library> in
# place of SOURCES for it; sonore_add_plugin() below is the front door.
function(_sonore_module_from TARGET SOURCES OBJECTS HELPER)
  if(OBJECTS AND SOURCES)
    message(FATAL_ERROR "${HELPER}(${TARGET}): SOURCES and OBJECTS are alternatives, not both")
  elseif(OBJECTS)
    if(NOT TARGET ${OBJECTS})
      message(FATAL_ERROR "${HELPER}(${TARGET}): OBJECTS names no target: ${OBJECTS}")
    endif()
    # A module with no sources of its own: the code and the usage
    # requirements (the SDK, the AU frameworks) both come from the object
    # library. Sourceless, so the linker language has to be said.
    add_library(${TARGET} MODULE)
    target_link_libraries(${TARGET} PRIVATE ${OBJECTS})
    set_target_properties(${TARGET} PROPERTIES LINKER_LANGUAGE CXX)
  elseif(SOURCES)
    add_library(${TARGET} MODULE ${SOURCES})
  else()
    message(FATAL_ERROR "${HELPER}(${TARGET}): SOURCES is required")
  endif()
endfunction()

# ── A setting put on a target reaches its code ───────────────────────────────
# Some targets a project names are not, or not only, where their source is
# compiled: an LV2's metadata generator is a second compile of it, an Android
# app another, and sonore_add_plugin()'s formats share <name>_objects. A
# definition put on GainLV2 reached the plugin and not the generator, whose
# TTL then numbered other ports than the binary had, and a host crashed; one
# put on Gain compiled nothing at all. So what the project puts on NAMED --
# definitions, include folders, compile options and features, link options,
# libraries and their folders, before or after this -- goes on COMPILED as well.
# Read when the build files are written, as the project sets them after the
# helper ran.
#
# Not what these helpers put there themselves: which format it is, and the
# page's header, which is generated for one target (see sonore_add_ui).
# SCOPE is PUBLIC for the object that several formats link: a library its code
# calls, each of them has to link.
function(_sonore_same_settings NAMED COMPILED SCOPE)
  target_compile_definitions(${COMPILED} PRIVATE
    "$<FILTER:$<TARGET_PROPERTY:${NAMED},COMPILE_DEFINITIONS>,EXCLUDE,^SONORE_(BUILD_(VST3|AU|LV2|STANDALONE)|AU_VIEW_CLASS|UI_ASSETS_HEADER)=>")
  target_include_directories(${COMPILED} PRIVATE "$<TARGET_PROPERTY:${NAMED},INCLUDE_DIRECTORIES>")
  target_compile_options(${COMPILED} PRIVATE "$<TARGET_PROPERTY:${NAMED},COMPILE_OPTIONS>")
  target_compile_features(${COMPILED} PRIVATE "$<TARGET_PROPERTY:${NAMED},COMPILE_FEATURES>")
  _sonore_same_libraries(${NAMED} ${COMPILED} ${SCOPE})
endfunction()

# What the linker is given alone, for a target that links the object and compiles
# nothing. The options too: -fsanitize=undefined is one of both, and a VST3 of
# code compiled with it, linked without it, built on Linux and did not load.
function(_sonore_same_libraries NAMED LINKED SCOPE)
  # NAMED links the object itself, which must not link itself in turn. Unlike
  # the other properties, this one is handed over with its expressions unread,
  # and "debug a optimized b" is one.
  string(REGEX REPLACE "([.+])" "[\\1]" _objects "${NAMED}_objects")
  target_link_libraries(${LINKED} ${SCOPE}
    "$<FILTER:$<TARGET_GENEX_EVAL:${NAMED},$<TARGET_PROPERTY:${NAMED},LINK_LIBRARIES>>,EXCLUDE,^${_objects}$>")
  target_link_directories(${LINKED} ${SCOPE} "$<TARGET_PROPERTY:${NAMED},LINK_DIRECTORIES>")
  # Not what a module exports, which each has of its own (_sonore_plugin_exports),
  # nor the name of a file the linker writes, which they would all write.
  set(_all "$<TARGET_PROPERTY:${NAMED},LINK_OPTIONS>")
  set(_file "[/-]([Mm][Aa][Pp]|[Pp][Dd][Bb]|[Ii][Mm][Pp][Ll][Ii][Bb]):")
  set(_shared "$<FILTER:${_all},EXCLUDE,version-script|exported_symbol|-Bsymbolic|^-Wl.-z.defs$|-Map|-map[^-a-z]|${_file}>")
  # The filter sees one word at a time, and such an option can be two: -Xlinker
  # and -Map=a.map, or -exported_symbols_list and a.txt. Half of one is worse
  # than all of it. A lone -Xlinker took the next word of the VST3's link line,
  # -shared, and it built and did not load. So where one is in two words, only
  # what cannot be the other half goes on: LINKER:a.map can, LINKER:-z,now not.
  set(_after_xlinker "$<AND:$<IN_LIST:-Xlinker,${_all}>,$<BOOL:$<FILTER:${_all},INCLUDE,^(--?version-script|--?(un)?exported_symbol|-Bsymbolic|--?Map|--?map[^-a-z]|${_file})>>>")
  set(_name "(^|[^-A-Za-z0-9_/.])--?(version-script|(un)?exported_symbols?(_list)?|Map|map)$")
  set(_before_value "$<BOOL:$<FILTER:${_all},INCLUDE,${_name}>>")
  set(_no_half "^((SHELL:|LINKER:|LINKER:SHELL:)(-Xlinker +-|-Wl.-|-[^XW])|-fsanitize|-fprofile|-fcoverage|-flto|-fuse-ld|-pthread$|--coverage$)")
  target_link_options(${LINKED} ${SCOPE}
    "$<IF:$<OR:${_after_xlinker},${_before_value}>,$<FILTER:$<FILTER:${_shared},EXCLUDE,${_name}>,INCLUDE,${_no_half}>,${_shared}>")
endfunction()

# ── What a Mac bundle is called ──────────────────────────────────────────────
# Its CFBundleIdentifier and version, for a format whose plist CMake writes.
# The identifier is the bundle's identity to macOS: an installer package looks
# for the one it updates by it, wherever that was moved to. Left out it is
# ours, and two vendors' MyFilter are one bundle -- so that is said, except in
# the SDK's own build, whose plugins are ours.
function(_sonore_bundle_identity HELPER TARGET BUNDLE_ID VERSION)
  if(NOT BUNDLE_ID)
    set(BUNDLE_ID "com.sonorie.${TARGET}")
    if(NOT CMAKE_SOURCE_DIR STREQUAL SONORE_SDK_DIR)
      message(WARNING "${HELPER}(${TARGET}): no BUNDLE_ID given, so this bundle's identifier is Sonorie's "
                      "default, ${BUNDLE_ID}, which every plugin whose target has that name shares. Pass "
                      "your own, like com.mycompany.myplugin.")
    endif()
  endif()
  if(NOT VERSION)
    set(VERSION "1.0.0")
  endif()
  set_target_properties(${TARGET} PROPERTIES
    MACOSX_BUNDLE_BUNDLE_NAME "${TARGET}"
    MACOSX_BUNDLE_GUI_IDENTIFIER "${BUNDLE_ID}"
    MACOSX_BUNDLE_BUNDLE_VERSION "${VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${VERSION}")
endfunction()

# ── sonore_add_clap(<target> SOURCES a.cpp [b.cpp ...] [BUNDLE_ID id] [VERSION v]) ──
# A CLAP is a plain shared library with a .clap extension exporting clap_entry.
# That is the whole format: no framework runtime, no code generation step.
# BUNDLE_ID and VERSION are the bundle's on macOS, and not used elsewhere; an
# id of its own for each format, com.mycompany.myplugin.clap for this one.
function(sonore_add_clap TARGET)
  cmake_parse_arguments(ARG "" "OBJECTS;BUNDLE_ID;VERSION" "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_clap ${TARGET})
  _sonore_module_from(${TARGET} "${ARG_SOURCES}" "${ARG_OBJECTS}" sonore_add_clap)
  target_link_libraries(${TARGET} PRIVATE sonore_sdk)
  set_target_properties(${TARGET} PROPERTIES
    PREFIX ""
    SUFFIX ".clap"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  if(APPLE)
    # macOS wants a bundle; the host looks for Contents/MacOS/<name>.
    set_target_properties(${TARGET} PROPERTIES
      BUNDLE TRUE
      BUNDLE_EXTENSION "clap")
    _sonore_bundle_identity(sonore_add_clap ${TARGET} "${ARG_BUNDLE_ID}" "${ARG_VERSION}")
    _sonore_plugin_exports(${TARGET} clap_entry)
  elseif(UNIX)
    # -Bsymbolic keeps our symbols ours when several plugins share a host process.
    target_link_options(${TARGET} PRIVATE -Wl,-Bsymbolic)
    _sonore_plugin_exports(${TARGET} clap_entry)
  endif()
endfunction()

# ── sonore_add_rt_test(<target> SOURCES a.cpp) ───────────────────────────────
# The real-time safety audit. Unlike the other host tests this does NOT load a
# built artifact: it compiles the plugin's own source into the test binary, so
# that replacing global operator new sees the wrapper's and the DSP's
# allocations. A test that dlopen'd the plugin would see neither -- the module
# brings its own allocator -- and would pass while proving nothing.
function(sonore_add_rt_test TARGET)
  cmake_parse_arguments(ARG "" "" "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_rt_test ${TARGET})
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "sonore_add_rt_test(${TARGET}): SOURCES is required")
  endif()
  # Through SONORE_SDK_DIR, like every other path in this file. A bare
  # tests/rt_safety_test.cpp resolves against the CALLER's directory -- the
  # rule at the top of this file -- and a consumer got "cannot find source"
  # for a file of ours. The suite is not installed, so say that instead.
  set(_rt "${SONORE_SDK_DIR}/tests/rt_safety_test.cpp")
  if(NOT EXISTS "${_rt}")
    message(FATAL_ERROR "sonore_add_rt_test(${TARGET}): the real-time audit lives in the "
                        "SDK's own test suite (tests/rt_safety_test.cpp), which only a source "
                        "checkout of the SDK has")
  endif()
  add_executable(${TARGET} "${_rt}" ${ARG_SOURCES})
  target_link_libraries(${TARGET} PRIVATE sonore_sdk)
  # The GUI compiles in as it does for a real plugin, but is never created:
  # a window is main-thread work by contract and is not what is measured here.
endfunction()

# ── sonore_add_vst3(<target> SOURCES a.cpp [...] [BUNDLE_ID id] [VERSION v]) ──
# A VST3 is a shared library exporting GetPluginFactory, shipped inside a bundle
# directory whose layout the host scans. The SAME sources as the CLAP target,
# with SONORE_BUILD_VST3 defined: one DSP, two formats, no drift. BUNDLE_ID and
# VERSION as sonore_add_clap's.
function(sonore_add_vst3 TARGET)
  cmake_parse_arguments(ARG "" "OBJECTS;BUNDLE_ID;VERSION" "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_vst3 ${TARGET})
  _sonore_module_from(${TARGET} "${ARG_SOURCES}" "${ARG_OBJECTS}" sonore_add_vst3)
  target_link_libraries(${TARGET} PRIVATE sonore_sdk)
  target_compile_definitions(${TARGET} PRIVATE SONORE_BUILD_VST3=1)
  target_include_directories(${TARGET} PRIVATE
    "${SONORE_SDK_DIR}/third_party/vst3")
  set_target_properties(${TARGET} PROPERTIES
    PREFIX ""
    SUFFIX ".vst3"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  # The bundle layout hosts actually scan. Windows and Linux use an architecture
  # folder; macOS uses a real bundle with an Info.plist.
  # The folder name is the TARGET architecture, and the VST3 spec spells each
  # one: x86_64-win / arm64-win / x86-win, x86_64-linux / aarch64-linux / ...
  # A hardcoded x86_64 built on an ARM box lands the binary in a folder the
  # host never scans -- installed, correct, and invisible.
  if(APPLE)
    set(_arch "MacOS")
  else()
    _sonore_vst3_arch(_arch)
  endif()

  if(APPLE)
    set_target_properties(${TARGET} PROPERTIES
      BUNDLE TRUE
      BUNDLE_EXTENSION "vst3")
    _sonore_bundle_identity(sonore_add_vst3 ${TARGET} "${ARG_BUNDLE_ID}" "${ARG_VERSION}")
    _sonore_plugin_exports(${TARGET} clap_entry GetPluginFactory bundleEntry bundleExit)
    _sonore_adhoc_sign(${TARGET})
  else()
    if(UNIX)
      target_link_options(${TARGET} PRIVATE -Wl,-Bsymbolic)
      _sonore_plugin_exports(${TARGET} clap_entry GetPluginFactory ModuleEntry ModuleExit)
    endif()
    # The bundle a host scans: vst3/<target>.vst3/Contents/<arch>/<binary>,
    # in a folder of its own beside the raw module, so it can be copied into a
    # VST3 folder as it is. Beside the module it cannot be called <target>.vst3
    # -- that is the module's own name -- which is why the first layout below
    # was <target>.vst3.bundle and had to be renamed by hand; it is still
    # assembled, for the tools that know it by that name. The binary inside is
    # <target>.vst3 on Windows and <target>.so on Linux, as the VST3 module
    # format names them; it was .vst3 on both.
    if(UNIX)
      set(_inner "${TARGET}.so")
    else()
      set(_inner "${TARGET}.vst3")
    endif()
    set(_bundle "$<TARGET_FILE_DIR:${TARGET}>/${TARGET}.vst3.bundle/Contents/${_arch}")
    set(_scanned "$<TARGET_FILE_DIR:${TARGET}>/vst3/${TARGET}.vst3/Contents/${_arch}")
    # VERBATIM, here and on every command below: without it a path reaches the
    # shell as it is, and a project in "Plugins (2026)", "it's mine" or "R&D"
    # did not build.
    add_custom_command(TARGET ${TARGET} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_bundle}"
      COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${TARGET}>" "${_bundle}/${TARGET}.vst3"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_scanned}"
      COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${TARGET}>" "${_scanned}/${_inner}"
      COMMENT "Assembling the ${TARGET} VST3 bundle" VERBATIM)
  endif()
endfunction()

# ── _sonore_vst3_arch(<out-var>) ─────────────────────────────────────────────
# The VST3 bundle's Contents/<arch> folder for a Windows or Linux build, from
# the processor CMake is actually compiling for (which under cross-compilation
# is not the machine's). Names per the VST3 SDK's "plug-in format structure".
function(_sonore_vst3_arch OUT)
  string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _p)
  if(WIN32)
    # On Windows CMAKE_SYSTEM_PROCESSOR is the HOST's unless a toolchain file
    # says otherwise: a Visual Studio build with -A Win32 or -A ARM64, or one
    # from an x86 developer prompt, reports AMD64, and a 32-bit plugin went
    # into Contents/x86_64-win -- where a 64-bit host fails to load it and a
    # 32-bit one, looking in x86-win, finds nothing. The compiler knows what
    # it targets (MSVC and clang-cl say x64, X86, ARM64, ARM64EC); failing
    # that the generator's platform, and then the pointer size.
    foreach(_v CMAKE_CXX_COMPILER_ARCHITECTURE_ID MSVC_CXX_ARCHITECTURE_ID CMAKE_GENERATOR_PLATFORM)
      if(NOT "${${_v}}" STREQUAL "")
        string(TOLOWER "${${_v}}" _p)
        break()
      endif()
    endforeach()
    if(CMAKE_SIZEOF_VOID_P EQUAL 4 AND _p MATCHES "^(amd64|x86_64|x64)$")
      set(_p "x86")
    endif()
    if(_p MATCHES "^(arm64|aarch64)$")
      set(_a "arm64-win")
    elseif(_p MATCHES "^(arm64ec)$")
      set(_a "arm64ec-win")
    elseif(_p MATCHES "^(x86|i[3-6]86|win32)$")
      set(_a "x86-win")
    else()
      set(_a "x86_64-win")
    endif()
  else()
    if(_p MATCHES "^(aarch64|arm64)$")
      set(_a "aarch64-linux")
    elseif(_p MATCHES "^arm")
      set(_a "armv7l-linux")
    elseif(_p MATCHES "^(i[3-6]86|x86)$")
      set(_a "i386-linux")
    else()
      set(_a "x86_64-linux")
    endif()
  endif()
  set(${OUT} "${_a}" PARENT_SCOPE)
endfunction()

# ── _sonore_adhoc_sign(<target>) ─────────────────────────────────────────────
# An AD-HOC code signature on a macOS BUNDLE. The linker already signs the
# Mach-O on Apple Silicon, but that is not the same seal: macOS validates the
# BUNDLE, and a bundle with no Contents/_CodeSignature is skipped in SILENCE.
# From the outside that is indistinguishable from a broken plugin -- the
# .component sits installed in ~/Library/Audio/Plug-Ins/Components, `auval -a`
# never lists it, and asking for it by type/subtype/manufacturer answers -50
# (paramErr) on the name and the version. That is the exact failure the first
# macOS CI run reported, with a correct Info.plist and a correct binary.
#
# `--sign -` is the ad-hoc identity: no certificate, no Apple account, no
# network, and enough for the registrar and for a host on the build machine.
# Shipping to OTHER people still needs a Developer ID signature and
# notarisation -- this replaces neither.
function(_sonore_adhoc_sign TARGET)
  if(NOT APPLE)
    return()
  endif()
  # codesign ships with macOS and exists nowhere else. Cross-building for
  # Darwin from Linux (builder/darwin) reached this POST_BUILD step and died
  # on `codesign: No such file or directory` -- make Error 127, which reports
  # a target that had linked perfectly as a build failure. On that path the
  # signature comes from rcodesign after the build (builder/worker.mjs), so
  # the absence is expected: say so out loud and step aside.
  find_program(SONORE_CODESIGN codesign)
  if(NOT SONORE_CODESIGN)
    message(STATUS "Sonore: no codesign on this machine (cross build) -- "
                   "${TARGET} is left for the builder to ad-hoc sign")
    return()
  endif()
  add_custom_command(TARGET ${TARGET} POST_BUILD
    COMMAND "${SONORE_CODESIGN}" --force --sign - --timestamp=none
            "$<TARGET_BUNDLE_DIR:${TARGET}>"
    COMMENT "Ad-hoc signing the ${TARGET} bundle" VERBATIM)
endfunction()

# major.minor.patch as the registrar has it: a byte each for the last two. A
# patch of 300 carried, and made 1.0.300 newer than 1.1.0: macOS went on
# loading the old one. A number left out is 0, as in project(... VERSION 1.1).
function(_sonore_au_version_int OUT VERSION)
  string(REPLACE "." ";" _parts "${VERSION}.0.0")
  list(GET _parts 0 _major)
  list(GET _parts 1 _minor)
  list(GET _parts 2 _patch)
  foreach(_part _minor _patch)
    if(${_part} GREATER 255)
      message(WARNING "An Audio Unit's version has room for 255 in its minor and patch numbers, "
                      "and ${VERSION} has ${${_part}}. It is registered as 255, so macOS cannot "
                      "tell it from other versions past that.")
      set(${_part} 255)
    endif()
  endforeach()
  math(EXPR _int "${_major} * 65536 + ${_minor} * 256 + ${_patch}")
  set(${OUT} ${_int} PARENT_SCOPE)
endfunction()

# major.minor.patch as Android's versionCode, three digits each for the last
# two. They had two, so 1.0.300 was newer than 1.1.0, which Android then
# refused to install over it. Every code is at least what it was, so an app
# already out can still be updated. A number left out is 0: 1.1 had code 1,
# and Android refused it over 1.0.0.
function(_sonore_android_version_code OUT VERSION)
  string(REGEX MATCH "^[0-9]+([.][0-9]+)?([.][0-9]+)?" _counted "${VERSION}")
  string(REPLACE "." ";" _parts "${_counted}.0.0")
  list(GET _parts 0 _major)
  list(GET _parts 1 _minor)
  list(GET _parts 2 _patch)
  if(_counted STREQUAL "")
    set(_major 0)
  endif()
  foreach(_part _minor _patch)
    if(${_part} GREATER 999)
      message(WARNING "An Android version code has room here for 999 in the minor and patch numbers, "
                      "and ${VERSION} has ${${_part}}. It is counted as 999.")
      set(${_part} 999)
    endif()
  endforeach()
  math(EXPR _code "${_major} * 1000000 + ${_minor} * 1000 + ${_patch}")
  if(_code LESS 1)
    set(_code 1)
  endif()
  if(NOT _counted STREQUAL VERSION)
    message(WARNING "VERSION is \"${VERSION}\", and only major.minor.patch in numbers counts for Android: the "
                    "app's version code is ${_code}. Android does not install an update whose code is lower, "
                    "and a store none whose code is not higher.")
  endif()
  set(${OUT} ${_code} PARENT_SCOPE)
endfunction()

# A bundle id as an Android package name, where every part starts with a letter
# and holds letters, digits and '_' alone: aapt2 refuses com.8dio.x and
# com.my-company.x, which Apple takes. An id that is one already stays as it
# is -- the package is the installed app's identity.
function(_sonore_android_package OUT ID)
  string(REGEX REPLACE "[^A-Za-z0-9_.]" "_" _id ".${ID}")
  string(REGEX REPLACE "[.]([0-9_])" ".p\\1" _id "${_id}")
  string(SUBSTRING "${_id}" 1 -1 _id)
  set(${OUT} "${_id}" PARENT_SCOPE)
endfunction()

# ── sonore_add_au(<target> SOURCES a.cpp [...]) ──────────────────────────────
# An Audio Unit is a macOS bundle whose Info.plist advertises the component in
# an AudioComponents array; the host reads that array to find the factory
# function. Same sources again, with SONORE_BUILD_AU defined.
#
# Built and auval-validated by the SDK workflow (.github/workflows/sdk.yml) on
# a macOS runner since 2026-09-01. Written without a Mac to compile on, and the
# first green run was the START of the work: see the au_wrapper.h banner.
# Text for an Info.plist, which is XML: a VENDOR of "Smith & Sons" written
# as it was made the file malformed, and a component whose plist cannot be
# read is never registered.
function(_sonore_xml_escape OUT TEXT)
  string(REPLACE "&" "&amp;" TEXT "${TEXT}")
  string(REPLACE "<" "&lt;" TEXT "${TEXT}")
  string(REPLACE ">" "&gt;" TEXT "${TEXT}")
  set(${OUT} "${TEXT}" PARENT_SCOPE)
endfunction()

function(sonore_add_au TARGET)
  cmake_parse_arguments(ARG "" "SUBTYPE;MANUFACTURER;TYPE;VERSION;OBJECTS;NAME;VENDOR;BUNDLE_ID" "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_au ${TARGET})
  # An AUv2 is a Mac bundle a host dlopens; iOS loads only AUv3.
  if(NOT APPLE OR CMAKE_SYSTEM_NAME STREQUAL "iOS")
    return()
  endif()
  # The version goes into the plist twice: as the strings a person reads and
  # as the packed integer (major<<16 | minor<<8 | patch) in the
  # AudioComponents entry, which is the one the registrar CACHES BY. It was a
  # literal 1.0.0 / 65536 for every plugin, so a rebuilt update kept the old
  # registration and Logic could go on loading the previous binary.
  if(NOT ARG_VERSION)
    set(ARG_VERSION "1.0.0")
  endif()
  if(NOT ARG_VERSION MATCHES "^[0-9]+(\\.[0-9]+)?(\\.[0-9]+)?$")
    message(FATAL_ERROR "sonore_add_au(${TARGET}): VERSION must be major.minor.patch, got '${ARG_VERSION}'")
  endif()
  _sonore_au_version_int(SONORE_AU_VERSION_INT "${ARG_VERSION}")
  set(SONORE_AU_VERSION "${ARG_VERSION}")
  # The identity a host registers the component under, and shows. Every
  # default is Sonorie's own, so a plugin that leaves them out is filed as one
  # of ours, and two of them installed together collide on Snr1/Sonr: said
  # here rather than discovered in a user's plug-in manager.
  set(_missing)
  foreach(_k SUBTYPE MANUFACTURER VENDOR)
    if(NOT ARG_${_k})
      list(APPEND _missing ${_k})
    endif()
  endforeach()
  if(_missing)
    string(REPLACE ";" ", " _missing "${_missing}")
    message(WARNING "sonore_add_au(${TARGET}): no ${_missing} given, so this AU registers with "
                    "Sonorie's defaults (subtype Snr1, manufacturer Sonr, shown as \"Sonorie: ...\"), "
                    "which every AU built without them shares. Pass your own four-character "
                    "SUBTYPE and MANUFACTURER codes and your VENDOR name.")
  endif()
  if(NOT ARG_SUBTYPE)
    set(ARG_SUBTYPE "Snr1")
  endif()
  if(NOT ARG_MANUFACTURER)
    set(ARG_MANUFACTURER "Sonr")
  endif()
  if(NOT ARG_VENDOR)
    set(ARG_VENDOR "Sonorie")
  endif()
  # What a host lists: "<VENDOR>: <NAME>". NAME defaults to the target's name.
  if(NOT ARG_NAME)
    set(ARG_NAME "${TARGET}")
  endif()
  if(NOT ARG_BUNDLE_ID)
    set(ARG_BUNDLE_ID "com.sonorie.${TARGET}")
  endif()
  # aufx = effect, aumu = instrument. Hosts file the two in different menus,
  # so an instrument declared as an effect is simply never found by a player.
  if(NOT ARG_TYPE)
    set(ARG_TYPE "aufx")
  endif()

  _sonore_module_from(${TARGET} "${ARG_SOURCES}" "${ARG_OBJECTS}" sonore_add_au)
  # CoreMIDI is here for the MIDI-OUTPUT path: au_wrapper.h builds a
  # MIDIPacketList for a plugin that produces MIDI (the arp example does), and
  # MIDIPacketListInit/Add are real symbols in that framework, not macros.
  target_link_libraries(${TARGET} PRIVATE sonore_sdk
    "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudio"
    "-framework CoreFoundation" "-framework CoreMIDI")
  target_compile_definitions(${TARGET} PRIVATE SONORE_BUILD_AU=1)
  # The class that makes the view, compiled in so that a host can find it in
  # the bundle. Named for this plugin and this version, because every plugin in
  # a DAW shares one set of names.
  string(MAKE_C_IDENTIFIER
    "SonoreAUView_${TARGET}_${ARG_MANUFACTURER}_${ARG_SUBTYPE}_${ARG_VERSION}" _view_class)
  target_sources(${TARGET} PRIVATE "${SONORE_SDK_DIR}/cmake/au_view_factory.mm")
  target_compile_definitions(${TARGET} PRIVATE SONORE_AU_VIEW_CLASS=${_view_class})
  target_link_libraries(${TARGET} PRIVATE "-framework Cocoa")
  set_target_properties(${TARGET} PROPERTIES
    BUNDLE TRUE
    BUNDLE_EXTENSION "component"
    XCODE_ATTRIBUTE_WRAPPER_EXTENSION "component"
    MACOSX_BUNDLE_BUNDLE_NAME "${TARGET}"
    MACOSX_BUNDLE_GUI_IDENTIFIER "${ARG_BUNDLE_ID}"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}-Info.plist")

  # The AudioComponents entry IS the registration: a host that cannot read it
  # never discovers the plugin, however correct the code is.
  _sonore_xml_escape(SONORE_AU_NAME "${TARGET}")
  _sonore_xml_escape(SONORE_AU_SUBTYPE "${ARG_SUBTYPE}")
  _sonore_xml_escape(SONORE_AU_MANUFACTURER "${ARG_MANUFACTURER}")
  _sonore_xml_escape(SONORE_AU_TYPE "${ARG_TYPE}")
  _sonore_xml_escape(SONORE_AU_VENDOR "${ARG_VENDOR}")
  _sonore_xml_escape(SONORE_AU_DISPLAY_NAME "${ARG_NAME}")
  _sonore_xml_escape(SONORE_AU_BUNDLE_ID "${ARG_BUNDLE_ID}")
  configure_file("${SONORE_SDK_DIR}/cmake/AudioUnit-Info.plist.in"
                 "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}-Info.plist" @ONLY)

  # The factory the plist names, and clap_entry because the same source defines
  # it. Every other format had an export list and the AU did not, so a bundle
  # exported every non-inline symbol it had -- the cross-plugin collision that
  # list exists to prevent, on the format a host loads many of at once.
  _sonore_plugin_exports(${TARGET} clap_entry SonoreAUFactory)
  # Without this the component is installed and never registered -- see
  # _sonore_adhoc_sign for what that looks like in an auval log.
  _sonore_adhoc_sign(${TARGET})
endfunction()

# ── _sonore_android_app(<target> SOURCES ... [NAME n] [BUNDLE_ID id] [VERSION v]) ──
# A plugin's standalone as an Android app: lib<target>.so, the activity
# (standalone_android.h, SONORE_ANDROID_ACTIVITY), packaged into <target>.apk
# with the Android SDK's own tools and no Gradle:
#
#   aapt2      the manifest, compiled against the platform's android.jar
#   javac, d8  the SDK's Java helper (sdk/android/java: MIDI devices and the
#              plugin's page, what the framework answers through callbacks)
#              into classes.dex
#   (zip)      the library added under lib/<abi>/, every entry STORED, by the
#              JDK's jar -- Android wants native code and resources.arsc
#              uncompressed so it can map them where they lie
#   zipalign   those entries aligned to 16 KB pages (Android 15's page size),
#              as the library's own segments are (sdk/CMakeLists.txt)
#   apksigner  signed with the debug key: ~/.android/debug.keystore when
#              Android Studio made one, else one made here
#
# What it needs is what an Android developer has: the SDK (found beside the
# NDK, or ANDROID_HOME), its build-tools and a platform (API 33 or later, for
# the Java), and a JDK (JAVA_HOME, or Android Studio's). Missing any, the library still builds and the APK
# step says what it lacked. <target>Install puts the APK on the attached
# device or emulator and starts it. Shipping needs your own signing key in
# place of the debug one.
function(_sonore_android_app TARGET)
  cmake_parse_arguments(ARG "" "NAME;BUNDLE_ID;VERSION" "SOURCES" ${ARGN})
  _sonore_check_args(_sonore_android_app ${TARGET})
  set(_lib ${TARGET}Activity)
  add_library(${_lib} SHARED ${ARG_SOURCES})
  target_link_libraries(${_lib} PRIVATE sonore_sdk)
  target_compile_definitions(${_lib} PRIVATE SONORE_BUILD_STANDALONE=1 SONORE_STANDALONE_NO_MAIN=1
                                             SONORE_ANDROID_ACTIVITY=1)
  _sonore_same_settings(${TARGET} ${_lib} PRIVATE)
  set_property(TARGET ${TARGET} APPEND PROPERTY SONORE_PAGE_ALSO_ON ${_lib})
  # lib<target>.so, the name the manifest's android.app.lib_name gives.
  set_target_properties(${_lib} PROPERTIES OUTPUT_NAME "${TARGET}")

  if(NOT ARG_NAME)
    set(ARG_NAME "${TARGET}")
  endif()
  if(NOT ARG_VERSION)
    set(ARG_VERSION "1.0.0")
  endif()
  if(NOT ARG_BUNDLE_ID)
    string(TOLOWER "com.sonorie.${TARGET}" ARG_BUNDLE_ID)
  endif()
  _sonore_android_package(_package "${ARG_BUNDLE_ID}")
  if(NOT _package STREQUAL ARG_BUNDLE_ID)
    message(STATUS "sonore_add_standalone(${TARGET}): \"${ARG_BUNDLE_ID}\" cannot be an Android package "
                   "name; the app's is ${_package}")
  endif()
  _sonore_android_version_code(_code "${ARG_VERSION}")

  # ── The Android SDK and a JDK ──
  set(_sdk "")
  foreach(_candidate "$ENV{ANDROID_HOME}" "$ENV{ANDROID_SDK_ROOT}" "${ANDROID_NDK}/../..")
    if(_candidate AND EXISTS "${_candidate}/platforms")
      get_filename_component(_sdk "${_candidate}" ABSOLUTE)
      break()
    endif()
  endforeach()
  set(_bt "")
  if(_sdk)
    file(GLOB _bts LIST_DIRECTORIES true "${_sdk}/build-tools/*")
    list(SORT _bts COMPARE NATURAL ORDER DESCENDING)
    foreach(_d ${_bts})
      if(EXISTS "${_d}/zipalign" OR EXISTS "${_d}/zipalign.exe")
        set(_bt "${_d}")
        break()
      endif()
    endforeach()
    file(GLOB _jars "${_sdk}/platforms/android-*/android.jar")
    list(SORT _jars COMPARE NATURAL ORDER DESCENDING)
    list(GET _jars 0 _androidJar)
    string(REGEX MATCH "platforms/android-([0-9]+)" _m "${_androidJar}")
    set(_platformLevel "${CMAKE_MATCH_1}")
    if(_platformLevel AND _platformLevel LESS 33)
      set(_androidJar "") # SonoreBridge.java names classes of Android 13
    endif()
  endif()
  set(_jdkHints "$ENV{JAVA_HOME}/bin" "C:/Program Files/Android/Android Studio/jbr/bin"
                "/Applications/Android Studio.app/Contents/jbr/Contents/Home/bin")
  find_program(SONORE_JAR jar HINTS ${_jdkHints})
  find_program(SONORE_JAVAC javac HINTS ${_jdkHints})
  find_program(SONORE_KEYTOOL keytool HINTS ${_jdkHints})
  if(NOT _sdk OR NOT _bt OR NOT _androidJar OR NOT SONORE_JAR OR NOT SONORE_KEYTOOL OR NOT SONORE_JAVAC)
    message(STATUS "sonore_add_standalone(${TARGET}): the APK is not packaged -- it needs the Android SDK "
                   "(build-tools and a platform of API 33 or later; set ANDROID_HOME) and a JDK (set JAVA_HOME). "
                   "lib${TARGET}.so is built.")
    return()
  endif()
  get_filename_component(_javaBin "${SONORE_JAR}" DIRECTORY)
  get_filename_component(_javaHome "${_javaBin}" DIRECTORY)
  set(_exe "")
  set(_bat "")
  if(CMAKE_HOST_WIN32)
    set(_exe ".exe")
    set(_bat ".bat")
  endif()

  # ── The manifest ──
  set(_dir "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}-apk")
  set(SONORE_ANDROID_PACKAGE "${_package}")
  set(SONORE_ANDROID_VERSION "${ARG_VERSION}")
  set(SONORE_ANDROID_VERSION_CODE "${_code}")
  set(SONORE_ANDROID_MIN_SDK 28)
  if(ANDROID_PLATFORM_LEVEL AND ANDROID_PLATFORM_LEVEL GREATER 28)
    set(SONORE_ANDROID_MIN_SDK ${ANDROID_PLATFORM_LEVEL})
  endif()
  set(SONORE_ANDROID_TARGET_SDK "${_platformLevel}")
  _sonore_xml_escape(SONORE_ANDROID_LABEL "${ARG_NAME}")
  set(SONORE_ANDROID_LIB "${TARGET}")
  set(SONORE_ANDROID_PERMISSIONS
      "  <uses-permission android:name=\"android.permission.RECORD_AUDIO\" />\n  <uses-permission android:name=\"android.permission.MODIFY_AUDIO_SETTINGS\" />")
  configure_file("${SONORE_SDK_DIR}/cmake/AndroidManifest.xml.in" "${_dir}/AndroidManifest.xml" @ONLY)

  # ── The key: Android Studio's debug key if there is one, else ours ──
  set(_home "$ENV{HOME}")
  if(CMAKE_HOST_WIN32 AND NOT _home)
    set(_home "$ENV{USERPROFILE}")
  endif()
  if(EXISTS "${_home}/.android/debug.keystore")
    set(_keystore "${_home}/.android/debug.keystore")
  else()
    set(_keystore "${CMAKE_BINARY_DIR}/sonore-debug.keystore")
    if(NOT EXISTS "${_keystore}")
      execute_process(COMMAND "${SONORE_KEYTOOL}" -genkeypair -keystore "${_keystore}" -storepass android
                              -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 -validity 10000
                              -dname "CN=Android Debug,O=Android,C=US"
                      OUTPUT_QUIET ERROR_QUIET)
    endif()
  endif()

  # The Java helper, once per app: javac against the platform, d8 to dex.
  set(_java "${SONORE_SDK_DIR}/android/java/com/sonorie/sonore/SonoreBridge.java")
  set(_dex "${_dir}/dex/classes.dex")
  add_custom_command(OUTPUT "${_dex}"
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${_dir}/classes"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_dir}/classes" "${_dir}/dex"
    COMMAND "${SONORE_JAVAC}" --release 11 -Xlint:-options -nowarn -cp "${_androidJar}" -d "${_dir}/classes" "${_java}"
    COMMAND ${CMAKE_COMMAND} -E chdir "${_dir}/classes" "${SONORE_JAR}" cf "${_dir}/classes.jar" .
    COMMAND ${CMAKE_COMMAND} -E env "JAVA_HOME=${_javaHome}"
            "${_bt}/d8${_bat}" --release --min-api ${SONORE_ANDROID_MIN_SDK} --lib "${_androidJar}"
            --output "${_dir}/dex" "${_dir}/classes.jar"
    DEPENDS "${_java}"
    COMMENT "Compiling the SDK's Java helper for ${TARGET}"
    VERBATIM)

  set(_apk "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}.apk")
  add_custom_command(OUTPUT "${_apk}"
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${_dir}/stage"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_dir}/stage/lib/${ANDROID_ABI}"
    COMMAND "${_bt}/aapt2${_exe}" link -o "${_dir}/base.apk" --manifest "${_dir}/AndroidManifest.xml"
            -I "${_androidJar}" --min-sdk-version ${SONORE_ANDROID_MIN_SDK}
            --target-sdk-version ${SONORE_ANDROID_TARGET_SDK}
    COMMAND ${CMAKE_COMMAND} -E chdir "${_dir}/stage" ${CMAKE_COMMAND} -E tar xf "${_dir}/base.apk"
    COMMAND ${CMAKE_COMMAND} -E copy "${_dex}" "${_dir}/stage/classes.dex"
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${_lib}>" "${_dir}/stage/lib/${ANDROID_ABI}/"
    # Without the debug information: a device has no use for it, and it is
    # most of the library's size. The built one keeps it, for a debugger.
    COMMAND "${CMAKE_STRIP}" --strip-unneeded "${_dir}/stage/lib/${ANDROID_ABI}/$<TARGET_FILE_NAME:${_lib}>"
    COMMAND ${CMAKE_COMMAND} -E remove -f "${_dir}/unaligned.apk" "${_dir}/aligned.apk"
    COMMAND "${SONORE_JAR}" cf0M "${_dir}/unaligned.apk" -C "${_dir}/stage" .
    COMMAND "${_bt}/zipalign${_exe}" -f -P 16 4 "${_dir}/unaligned.apk" "${_dir}/aligned.apk"
    COMMAND ${CMAKE_COMMAND} -E env "JAVA_HOME=${_javaHome}"
            "${_bt}/apksigner${_bat}" sign --ks "${_keystore}" --ks-pass pass:android --key-pass pass:android
            --ks-key-alias androiddebugkey --out "${_apk}" "${_dir}/aligned.apk"
    DEPENDS ${_lib} "${_dir}/AndroidManifest.xml" "${_dex}"
    COMMENT "Packaging ${TARGET}.apk"
    VERBATIM)
  add_custom_target(${TARGET}Apk ALL DEPENDS "${_apk}")

  find_program(SONORE_ADB adb HINTS "${_sdk}/platform-tools")
  if(SONORE_ADB)
    add_custom_target(${TARGET}Install
      COMMAND "${SONORE_ADB}" install -r "${_apk}"
      COMMAND "${SONORE_ADB}" shell am start -n "${_package}/android.app.NativeActivity"
      DEPENDS ${TARGET}Apk
      COMMENT "Installing and starting ${TARGET}.apk"
      VERBATIM)
  endif()
endfunction()

# The platform an iOS bundle says it is for, as Xcode writes it: what the
# simulator and a device each check when the app is installed.
function(_sonore_ios_platform out)
  if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
    set(${out} "iPhoneSimulator" PARENT_SCOPE)
  else()
    set(${out} "iPhoneOS" PARENT_SCOPE)
  endif()
endfunction()

# ── _sonore_ios_app(<target> SOURCES ... [NAME n] [BUNDLE_ID id] [VERSION v] [MIN_IOS 15.0]) ──
# A plugin's standalone as an iPhone and iPad app: <target>.app, the same
# binary as every standalone (standalone.h's main, so `--verify` runs it
# offline in a simulator) whose interactive mode is UIKit's
# (standalone_ios.h). Signed ad hoc, which a simulator runs; a device needs
# your team's signature (CODE_SIGN_IDENTITY and a provisioning profile in
# Xcode, or codesign before installing). An AUv3 names this app as its
# CONTAINER and is embedded in its PlugIns.
function(_sonore_ios_app TARGET)
  cmake_parse_arguments(ARG "" "NAME;BUNDLE_ID;VERSION;MIN_IOS" "SOURCES" ${ARGN})
  _sonore_check_args(_sonore_ios_app ${TARGET})
  if(NOT ARG_NAME)
    set(ARG_NAME "${TARGET}")
  endif()
  if(NOT ARG_VERSION)
    set(ARG_VERSION "1.0.0")
  endif()
  if(NOT ARG_BUNDLE_ID)
    string(TOLOWER "com.sonorie.${TARGET}" ARG_BUNDLE_ID)
  endif()
  if(NOT ARG_MIN_IOS)
    set(ARG_MIN_IOS "15.0")
  endif()
  add_executable(${TARGET} MACOSX_BUNDLE ${ARG_SOURCES})
  target_link_libraries(${TARGET} PRIVATE sonore_sdk
    "-framework UIKit" "-framework Foundation" "-framework CoreGraphics" "-framework QuartzCore"
    "-framework AVFoundation" "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreMIDI"
    "-framework CoreFoundation" "-framework WebKit" "-framework CoreAudioKit" objc)
  target_compile_definitions(${TARGET} PRIVATE SONORE_BUILD_STANDALONE=1)
  set(SONORE_IOS_EXECUTABLE "${TARGET}")
  _sonore_xml_escape(SONORE_IOS_DISPLAY_NAME "${ARG_NAME}")
  _sonore_xml_escape(SONORE_IOS_BUNDLE_ID "${ARG_BUNDLE_ID}")
  set(SONORE_IOS_VERSION "${ARG_VERSION}")
  set(SONORE_IOS_MIN "${ARG_MIN_IOS}")
  _sonore_ios_platform(SONORE_IOS_PLATFORM)
  _sonore_xml_escape(SONORE_IOS_MIC_USAGE
    "${ARG_NAME} processes what the microphone hears, while the sound goes to headphones.")
  configure_file("${SONORE_SDK_DIR}/cmake/iOS-App-Info.plist.in"
                 "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}-Info.plist" @ONLY)
  set_target_properties(${TARGET} PROPERTIES
    MACOSX_BUNDLE_GUI_IDENTIFIER "${ARG_BUNDLE_ID}"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}-Info.plist"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${ARG_BUNDLE_ID}")
  # Ad hoc, as every Apple bundle here: what a simulator accepts. Re-signed
  # by sonore_add_auv3 after it embeds an extension.
  find_program(SONORE_CODESIGN codesign)
  if(SONORE_CODESIGN)
    add_custom_command(TARGET ${TARGET} POST_BUILD
      COMMAND "${SONORE_CODESIGN}" --force --sign - --timestamp=none "$<TARGET_BUNDLE_DIR:${TARGET}>"
      COMMENT "Ad-hoc signing ${TARGET}.app" VERBATIM)
  endif()
endfunction()

# ── sonore_add_standalone(<target> SOURCES a.cpp [...] [NAME n] [BUNDLE_ID id] [VERSION v] [MIN_IOS 15.0] [UI_DIR d [UI_ENTRY f]]) ──
# A runnable app from the same plugin source: window + webview faceplate + OS
# audio. Also the CI-friendly offline modes (--verify / --render out.wav),
# which need no audio device and no display.
#
# On Android, <target> is that program for an adb shell (it renders, verifies
# and plays), and the app is <target>.apk beside it: see _sonore_android_app.
# On iOS, <target>.app is both: see _sonore_ios_app. NAME, BUNDLE_ID and
# VERSION are the app's label, package and version there (a BUNDLE_ID that
# Android does not take as a package is made into one), and are not used
# on the desktop; MIN_IOS is the oldest iOS the app installs on. UI_DIR (and
# UI_ENTRY) is sonore_add_ui() on the app.
function(sonore_add_standalone TARGET)
  cmake_parse_arguments(ARG "" "NAME;BUNDLE_ID;VERSION;MIN_IOS;UI_DIR;UI_ENTRY" "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_standalone ${TARGET})
  set(_ui_args)
  if(ARG_UI_DIR)
    set(_ui_args DIR "${ARG_UI_DIR}")
    if(ARG_UI_ENTRY)
      list(APPEND _ui_args ENTRY "${ARG_UI_ENTRY}")
    endif()
  endif()
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "sonore_add_standalone(${TARGET}): SOURCES is required")
  endif()

  if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(_app_args)
    foreach(_k NAME BUNDLE_ID VERSION MIN_IOS)
      if(ARG_${_k})
        list(APPEND _app_args ${_k} "${ARG_${_k}}")
      endif()
    endforeach()
    _sonore_ios_app(${TARGET} SOURCES ${ARG_SOURCES} ${_app_args})
    if(_ui_args AND TARGET ${TARGET})
      sonore_add_ui(${TARGET} ${_ui_args})
    endif()
    return()
  endif()

  add_executable(${TARGET} ${ARG_SOURCES})
  target_link_libraries(${TARGET} PRIVATE sonore_sdk)
  target_compile_definitions(${TARGET} PRIVATE SONORE_BUILD_STANDALONE=1)

  if(WIN32)
    # A console app on purpose: the offline modes print their verdicts, and an
    # interactive run simply also has a console. WASAPI needs COM; shell32
    # splits the UTF-16 command line, because argv is not UTF-8 on Windows.
    target_link_libraries(${TARGET} PRIVATE ole32 shell32)
  elseif(APPLE)
    # CoreMIDI for the live MIDI in/out devices the standalone opens; the
    # Linux equivalent (ALSA) is dlopened, which is why only this platform
    # needs the framework named here.
    target_link_libraries(${TARGET} PRIVATE
      "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudio"
      "-framework CoreMIDI" "-framework Cocoa" objc)
  elseif(UNIX)
    # ALSA and GTK are dlopened; only dl and threads are linked.
    find_package(Threads REQUIRED)
    target_link_libraries(${TARGET} PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
  endif()
  if(ANDROID)
    set(_app_args)
    foreach(_k NAME BUNDLE_ID VERSION)
      if(ARG_${_k})
        list(APPEND _app_args ${_k} "${ARG_${_k}}")
      endif()
    endforeach()
    _sonore_android_app(${TARGET} SOURCES ${ARG_SOURCES} ${_app_args})
  endif()
  # Last, when every target it goes on is there.
  if(_ui_args)
    sonore_add_ui(${TARGET} ${_ui_args})
  endif()
endfunction()

# ── sonore_add_lv2(<target> SOURCES a.cpp [...]) ─────────────────────────────
# An LV2 bundle: <target>.lv2/ holding the binary plus manifest.ttl and
# plugin.ttl. The TTLs are GENERATED by a companion executable built from the
# same source, so the metadata can never disagree with connect_port(), which
# in a real host is a crash, not a warning.
function(sonore_add_lv2 TARGET)
  cmake_parse_arguments(ARG "" "OBJECTS" "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_lv2 ${TARGET})
  # No LV2 host runs on Android, and its UI half is X11's: skipped, as AU is
  # skipped off Apple, so one CMakeLists builds there too.
  if(ANDROID)
    return()
  endif()

  set(_bundle "$<TARGET_FILE_DIR:${TARGET}>/${TARGET}.lv2")

  _sonore_module_from(${TARGET} "${ARG_SOURCES}" "${ARG_OBJECTS}" sonore_add_lv2)
  target_link_libraries(${TARGET} PRIVATE sonore_sdk)
  target_compile_definitions(${TARGET} PRIVATE SONORE_BUILD_LV2=1)
  target_include_directories(${TARGET} PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  set_target_properties(${TARGET} PROPERTIES
    PREFIX ""
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
  if(APPLE)
    # The two it defines there, and no lv2ui_descriptor: there is no LV2
    # window on a Mac, and a cross linker refuses a listed name that is not
    # defined (see _sonore_plugin_exports). Without a list a Mac's LV2
    # exported some fifty of libc++'s templates beside them.
    _sonore_plugin_exports(${TARGET} clap_entry lv2_descriptor)
  elseif(UNIX)
    target_link_options(${TARGET} PRIVATE -Wl,-Bsymbolic)
    _sonore_plugin_exports(${TARGET} clap_entry lv2_descriptor lv2ui_descriptor)
  endif()

  if(ARG_OBJECTS)
    # The generator is a main() plus the object every format shares -- see
    # sonore_lv2_ttlgen_main in lv2_wrapper.h. Compiling the whole plugin a
    # second time to print two text files was the costliest way to do it.
    add_executable(${TARGET}_ttlgen "${SONORE_SDK_DIR}/cmake/lv2_ttlgen_main.cpp")
    target_link_libraries(${TARGET}_ttlgen PRIVATE ${ARG_OBJECTS})
  else()
    add_executable(${TARGET}_ttlgen ${ARG_SOURCES})
    target_link_libraries(${TARGET}_ttlgen PRIVATE sonore_sdk)
    target_compile_definitions(${TARGET}_ttlgen PRIVATE SONORE_BUILD_LV2=1 SONORE_LV2_TTLGEN=1)
    target_include_directories(${TARGET}_ttlgen PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
    _sonore_same_settings(${TARGET} ${TARGET}_ttlgen PRIVATE)
  endif()

  add_custom_command(TARGET ${TARGET} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_bundle}"
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${TARGET}>"
            "${_bundle}/$<TARGET_FILE_NAME:${TARGET}>"
    COMMENT "Assembling the ${TARGET}.lv2 bundle" VERBATIM)
  # The generator writes into the folder it is run IN, named ".", and is never
  # handed the folder's path. On Windows a program's argv arrives in the ANSI
  # code page, so a project under C:\Users\José reached the generator as
  # "Jos\xE9" -- not UTF-8, which is what the SDK's file calls read -- and the
  # build failed on "cannot write .../manifest.ttl", taking every format and
  # the app down with it. The working directory reaches it intact, whatever
  # the path is written in. A separate command, as it needs the folder the
  # one above makes.
  add_custom_command(TARGET ${TARGET} POST_BUILD
    COMMAND ${TARGET}_ttlgen . "$<TARGET_FILE_NAME:${TARGET}>"
    WORKING_DIRECTORY "${_bundle}"
    COMMENT "Writing the ${TARGET}.lv2 metadata" VERBATIM)
  add_dependencies(${TARGET} ${TARGET}_ttlgen)
endfunction()

# ── sonore_add_ui(<target> DIR <folder> [ENTRY index.html]) ──────────────────
# Compiles a folder into <target> and serves it to the web editor at the
# page's own origin (sonore/ui_assets.h): the page's scripts, ES modules,
# images, fonts, HDRIs, models and wasm load by relative URL, the way they do
# from a web server -- `import * as THREE from "./three.module.min.js"`, a
# loader fetching "studio.hdr". With ENTRY the page itself comes from the
# folder too, and SONORE_UI_HTML is not needed; ENTRY must sit at the top of
# the folder, because the page is served at the root and its relative URLs
# resolve from there.
#
# DIR is relative to the CMakeLists.txt that calls this. The folder is read
# at BUILD time (cmake/SonoreEmbedUi.cmake), so editing a file in it rebuilds
# the plugin; adding or removing a file is picked up by the next configure,
# which the build triggers itself (CONFIGURE_DEPENDS). Call it on every target
# that opens the editor: sonore_add_plugin() and sonore_add_standalone() do it
# for their own targets when handed UI_DIR.
function(sonore_add_ui TARGET)
  cmake_parse_arguments(ARG "" "DIR;ENTRY" "" ${ARGN})
  _sonore_check_args(sonore_add_ui ${TARGET})
  if(NOT TARGET ${TARGET})
    message(FATAL_ERROR "sonore_add_ui(${TARGET}): no such target")
  endif()
  if(NOT ARG_DIR)
    message(FATAL_ERROR "sonore_add_ui(${TARGET}): DIR is required")
  endif()
  get_filename_component(_dir "${ARG_DIR}" ABSOLUTE)
  if(NOT IS_DIRECTORY "${_dir}")
    message(FATAL_ERROR "sonore_add_ui(${TARGET}): ${_dir} is not a folder")
  endif()
  if(ARG_ENTRY MATCHES "[/\\\\]")
    message(FATAL_ERROR "sonore_add_ui(${TARGET}): ENTRY ${ARG_ENTRY} must be a file at the top of the folder")
  endif()
  if(ARG_ENTRY AND NOT EXISTS "${_dir}/${ARG_ENTRY}")
    message(FATAL_ERROR "sonore_add_ui(${TARGET}): ENTRY ${ARG_ENTRY} is not in ${_dir}")
  endif()
  # A [ in the folder's path escaped for the glob, and the names with one in
  # them given on their own below: see SonoreEmbedUi.cmake.
  string(REGEX REPLACE "([][*?])" "[\\1]" _glob "${_dir}")
  file(GLOB_RECURSE _found CONFIGURE_DEPENDS "${_glob}/*")
  string(ASCII 1 _open)
  string(ASCII 2 _close)
  string(REPLACE "[" "${_open}" _found "${_found}")
  string(REPLACE "]" "${_close}" _found "${_found}")
  set(_out "${CMAKE_CURRENT_BINARY_DIR}/sonore_ui/${TARGET}/sonore_ui_assets.h")
  # cl.exe compiles a long string in memory that grows with the square of its
  # length: see SonoreEmbedUi.cmake.
  set(_numbers OFF)
  if(MSVC)
    set(_numbers ON)
  endif()
  # Which files there are and how old, in a file the header depends on beside
  # them. By the files' dates alone, one copied in with an old date (out of a
  # zip, or by Explorer) was not newer than the header and stayed out of the
  # plugin, and one taken out of the folder stayed in it. Written only when it
  # is another, or every configure would embed the folder again.
  set(_listed "${ARG_ENTRY}")
  add_custom_command(OUTPUT "${_out}"
    COMMAND "${CMAKE_COMMAND}" "-DDIR=${_dir}" "-DOUT=${_out}" "-DENTRY=${ARG_ENTRY}" "-DNUMBERS=${_numbers}"
            -P "${SONORE_SDK_DIR}/cmake/SonoreEmbedUi.cmake"
    DEPENDS "${SONORE_SDK_DIR}/cmake/SonoreEmbedUi.cmake" "${_out}.files"
    COMMENT "Embedding the ${TARGET} interface from ${ARG_DIR}"
    VERBATIM)
  foreach(_f IN LISTS _found)
    string(REPLACE "${_open}" "[" _f "${_f}")
    string(REPLACE "${_close}" "]" _f "${_f}")
    if(EXISTS "${_f}") # half of a name with a ; in it is not; the build says so
      add_custom_command(OUTPUT "${_out}" APPEND DEPENDS "${_f}")
      file(SIZE "${_f}" _size)
      file(TIMESTAMP "${_f}" _date "%s" UTC)
      string(APPEND _listed "\n${_f} ${_size} ${_date}")
    endif()
  endforeach()
  string(SHA256 _listed "${_listed}")
  set(_was "")
  if(EXISTS "${_out}.files")
    file(READ "${_out}.files" _was)
  endif()
  if(NOT _was STREQUAL _listed)
    file(WRITE "${_out}.files" "${_listed}")
  endif()
  target_sources(${TARGET} PRIVATE "${_out}")
  target_compile_definitions(${TARGET} PRIVATE "SONORE_UI_ASSETS_HEADER=\"${_out}\"")
  # And where else the target's source is compiled. A standalone is two targets
  # on Android, and the app is the other one (_sonore_android_app): with the
  # folder in the shell program alone, the APK opened without its page. A
  # sonore_add_plugin() target compiles nothing itself. One that has its page
  # from UI_DIR keeps it.
  get_target_property(_others ${TARGET} SONORE_PAGE_ALSO_ON)
  if(_others)
    foreach(_other IN LISTS _others)
      get_target_property(_defs ${_other} COMPILE_DEFINITIONS)
      if(NOT _defs MATCHES "SONORE_UI_ASSETS_HEADER=\"")
        sonore_add_ui(${_other} ${ARGN})
      endif()
    endforeach()
  endif()
endfunction()

# ── sonore_add_plugin(<name> SOURCES a.cpp [CLAP <t>] [VST3 <t>] [AU <t>] [AUV3 <t>] [LV2 <t>] [AAX <t>]) ──
#
#   sonore_add_plugin(MyPlugin SOURCES plugin.cpp
#     CLAP MyPlugin  VST3 MyPluginVST3  AU MyPluginAU  AUV3 MyPluginAUv3  LV2 MyPluginLV2  AAX MyPluginAAX
#     AU_SUBTYPE "Mypl" AU_MANUFACTURER "Manu" AU_TYPE aufx  AUV3_SUBTYPE "Myp3"  VERSION 1.2.0
#     [AUV3_CONTAINER MyPluginApp]
#     AU_VENDOR "My Company" AU_NAME "My Plugin" BUNDLE_ID com.mycompany.myplugin
#     AAX_MANUFACTURER "Manu" AAX_PRODUCT "Mypl"
#     [UI_DIR ui UI_ENTRY index.html])
#
# One compile of the source, then one bundle per format named, each the same
# artifact the single-format helper would have produced under that name. AU
# is skipped off macOS as sonore_add_au() is; LV2 builds wherever it is
# named, so a Linux-only LV2 is the caller's if(). The standalone is not here
# on purpose: it is an executable with a main loop of its own, and its object
# cannot be a module's.
#
# AAX is the exception to the one compile: it is compiled on its own by
# sonore_add_aax(), against the developer's copy of Avid's SDK. In the shared
# object, the AAX code would make every other bundle need Avid's library to
# link. Without SONORE_AAX_SDK_ROOT it is skipped, as sonore_add_aax() says.
# AUv3 is the other: sonore_add_auv3() compiles it on its own, as an app
# extension linking AVFoundation, CoreAudioKit and WebKit, which no host
# loading the other formats should pay for. It takes the AU_* identity, with
# AUV3_SUBTYPE for its own code (a product shipping AUv2 and AUv3 needs two,
# or a Mac host sees one component twice); Apple platforms only.
#
# UI_DIR (and UI_ENTRY) is sonore_add_ui() on each of those compiles: the
# shared object, and AUv3's and AAX's own.
#
# A definition, an include folder, a compile or link option or a library put on
# <name> afterwards -- target_compile_definitions(MyPlugin PRIVATE PRO=1) -- goes to
# all of those compiles too, so <name> has to be the CLAP's, the VST3's, the
# AU's or the LV2's target. On another of those four it reaches no code, as the
# object is all of theirs; on the AUv3's or the AAX's it is for that one alone.
#
# The exception is an INTERFACE library that has source files. CMake compiles
# those in every target that links the library, so on <name> its functions are
# in the object and in each format again, and nothing links. It goes on the
# object, <name>_objects (and on the AUv3's and the AAX's target, when there is
# one), and not into link_libraries() before the call.
#
# BUNDLE_ID is who the bundles are to macOS: the Audio Units take it as it is,
# and the CLAP, the VST3 and the AAX with .clap, .vst3 and .aax after it.
# AU_BUNDLE_ID gives the Audio Units another, and stands for BUNDLE_ID where
# that is left out.
function(sonore_add_plugin NAME)
  cmake_parse_arguments(ARG "" "CLAP;VST3;AU;AUV3;LV2;AAX;AU_SUBTYPE;AU_MANUFACTURER;AU_TYPE;AU_VENDOR;AU_NAME;AU_BUNDLE_ID;AUV3_SUBTYPE;AUV3_CONTAINER;AAX_MANUFACTURER;AAX_PRODUCT;BUNDLE_ID;VERSION;UI_DIR;UI_ENTRY"
                        "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_plugin ${NAME})
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "sonore_add_plugin(${NAME}): SOURCES is required")
  endif()
  set(_ui_args)
  if(ARG_UI_DIR)
    set(_ui_args DIR "${ARG_UI_DIR}")
    if(ARG_UI_ENTRY)
      list(APPEND _ui_args ENTRY "${ARG_UI_ENTRY}")
    endif()
  elseif(ARG_UI_ENTRY)
    message(FATAL_ERROR "sonore_add_plugin(${NAME}): UI_ENTRY needs UI_DIR")
  endif()
  if(NOT (ARG_CLAP OR ARG_VST3 OR ARG_AU OR ARG_AUV3 OR ARG_LV2 OR ARG_AAX))
    message(FATAL_ERROR "sonore_add_plugin(${NAME}): name at least one format target (CLAP/VST3/AU/AUV3/LV2/AAX)")
  endif()
  if(NOT ARG_BUNDLE_ID)
    set(ARG_BUNDLE_ID "${ARG_AU_BUNDLE_ID}")
  elseif(NOT ARG_AU_BUNDLE_ID)
    set(ARG_AU_BUNDLE_ID "${ARG_BUNDLE_ID}")
  endif()
  # The CLAP's, the VST3's and the AAX's, each with its own format's word.
  foreach(_k CLAP VST3 AAX)
    string(TOLOWER "${_k}" _format)
    set(_bundle_${_k})
    if(ARG_BUNDLE_ID)
      list(APPEND _bundle_${_k} BUNDLE_ID "${ARG_BUNDLE_ID}.${_format}")
    endif()
    if(ARG_VERSION)
      list(APPEND _bundle_${_k} VERSION "${ARG_VERSION}")
    endif()
  endforeach()
  # A phone builds what a phone runs. iOS loads AUv3 alone, in its app;
  # Android loads no plugin format at all (the app is sonore_add_standalone's).
  if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR ANDROID)
    foreach(_k CLAP VST3 AU LV2 AAX)
      set(ARG_${_k} "")
    endforeach()
    if(ANDROID)
      set(ARG_AUV3 "")
    endif()
    if(NOT ARG_AUV3)
      return()
    endif()
  endif()
  if(ARG_AUV3 AND APPLE)
    set(_auv3_args)
    foreach(_k MANUFACTURER TYPE VENDOR NAME BUNDLE_ID)
      if(ARG_AU_${_k})
        list(APPEND _auv3_args ${_k} "${ARG_AU_${_k}}")
      endif()
    endforeach()
    if(ARG_AUV3_SUBTYPE)
      list(APPEND _auv3_args SUBTYPE "${ARG_AUV3_SUBTYPE}")
    elseif(ARG_AU_SUBTYPE)
      list(APPEND _auv3_args SUBTYPE "${ARG_AU_SUBTYPE}")
    endif()
    if(ARG_VERSION)
      list(APPEND _auv3_args VERSION "${ARG_VERSION}")
    endif()
    # The app it ships in, on iOS, where it is the plugin's own app. On the
    # Mac the standalone is a plain program, and a small app is made instead.
    if(ARG_AUV3_CONTAINER AND CMAKE_SYSTEM_NAME STREQUAL "iOS")
      list(APPEND _auv3_args CONTAINER ${ARG_AUV3_CONTAINER})
    endif()
    sonore_add_auv3(${ARG_AUV3} SOURCES ${ARG_SOURCES} ${_auv3_args})
    if(_ui_args AND TARGET ${ARG_AUV3})
      sonore_add_ui(${ARG_AUV3} ${_ui_args})
    endif()
  endif()
  if(ARG_AAX)
    set(_aax_args)
    foreach(_k MANUFACTURER PRODUCT)
      if(ARG_AAX_${_k})
        list(APPEND _aax_args ${_k} "${ARG_AAX_${_k}}")
      endif()
    endforeach()
    sonore_add_aax(${ARG_AAX} SOURCES ${ARG_SOURCES} ${_aax_args} ${_bundle_AAX})
    if(_ui_args AND TARGET ${ARG_AAX})
      sonore_add_ui(${ARG_AAX} ${_ui_args})
    endif()
  endif()
  if(NOT (ARG_CLAP OR ARG_VST3 OR ARG_AU OR ARG_LV2))
    return()
  endif()
  if(ARG_AU AND NOT APPLE)
    set(ARG_AU "")
  endif()
  if(ARG_LV2 AND ANDROID)
    set(ARG_LV2 "")
  endif()

  set(_obj ${NAME}_objects)
  add_library(${_obj} OBJECT ${ARG_SOURCES})
  target_link_libraries(${_obj} PUBLIC sonore_sdk)
  if(_ui_args)
    sonore_add_ui(${_obj} ${_ui_args})
  endif()
  # The properties a module would have had, on the object that goes into one.
  set_target_properties(${_obj} PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
  if(ARG_VST3)
    target_compile_definitions(${_obj} PRIVATE SONORE_BUILD_VST3=1)
    target_include_directories(${_obj} PRIVATE "${SONORE_SDK_DIR}/third_party/vst3")
  endif()
  if(ARG_LV2)
    target_compile_definitions(${_obj} PRIVATE SONORE_BUILD_LV2=1)
    target_include_directories(${_obj} PRIVATE "${SONORE_SDK_DIR}/third_party/lv2/include")
  endif()
  if(ARG_AU)
    target_compile_definitions(${_obj} PRIVATE SONORE_BUILD_AU=1)
    # PUBLIC: every module built from this object holds the AU code, so every
    # one of them resolves these at link time, not only the .component.
    target_link_libraries(${_obj} PUBLIC
      "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreAudio"
      "-framework CoreFoundation" "-framework CoreMIDI")
  endif()

  if(ARG_CLAP)
    sonore_add_clap(${ARG_CLAP} OBJECTS ${_obj} ${_bundle_CLAP})
  endif()
  if(ARG_VST3)
    sonore_add_vst3(${ARG_VST3} OBJECTS ${_obj} ${_bundle_VST3})
  endif()
  if(ARG_AU)
    set(_au_args)
    foreach(_k SUBTYPE MANUFACTURER TYPE VENDOR NAME BUNDLE_ID)
      if(ARG_AU_${_k})
        list(APPEND _au_args ${_k} "${ARG_AU_${_k}}")
      endif()
    endforeach()
    if(ARG_VERSION)
      list(APPEND _au_args VERSION "${ARG_VERSION}")
    endif()
    sonore_add_au(${ARG_AU} OBJECTS ${_obj} ${_au_args})
  endif()
  if(ARG_LV2)
    sonore_add_lv2(${ARG_LV2} OBJECTS ${_obj})
  endif()

  # What the project puts on <name> is for the plugin: for every compile of it.
  if(NAME STREQUAL ARG_CLAP OR NAME STREQUAL ARG_VST3 OR NAME STREQUAL ARG_AU OR NAME STREQUAL ARG_LV2)
    _sonore_same_settings(${NAME} ${_obj} PUBLIC)
    set_property(TARGET ${NAME} APPEND PROPERTY SONORE_PAGE_ALSO_ON ${_obj})
    # On each format itself too, not through the object alone: CMake gives an
    # OBJECT library's code only to what links it directly, and a VST3 without
    # it built on Linux and did not load.
    foreach(_format ${ARG_CLAP} ${ARG_VST3} ${ARG_AU} ${ARG_LV2})
      if(NOT _format STREQUAL NAME)
        _sonore_same_libraries(${NAME} ${_format} PRIVATE)
      endif()
    endforeach()
    if(ARG_LV2)
      _sonore_same_libraries(${NAME} ${ARG_LV2}_ttlgen PRIVATE)
    endif()
    foreach(_own ${ARG_AUV3} ${ARG_AAX})
      if(TARGET ${_own})
        _sonore_same_settings(${NAME} ${_own} PRIVATE)
        set_property(TARGET ${NAME} APPEND PROPERTY SONORE_PAGE_ALSO_ON ${_own})
      endif()
    endforeach()
  endif()
endfunction()

# ── sonore_add_aax(<target> SOURCES a.cpp [...] MANUFACTURER Manu [PRODUCT Prod] [BUNDLE_ID id] [VERSION v]) ──
# An AAX Native plugin for Pro Tools: a module named <target>.aaxplugin, in the
# bundle Pro Tools scans. Same sources again, with SONORE_BUILD_AAX defined.
#
# Built against the developer's OWN copy of Avid's AAX SDK, which this
# repository does not carry: Avid distributes it to registered AAX developers,
# under their licence or the GPLv3. Set SONORE_AAX_SDK_ROOT to the unpacked SDK
# (the folder holding Interfaces/ and Libs/). Without it the target is skipped,
# loudly, and nothing else in the build changes.
#
# MANUFACTURER is the developer's four-character code and PRODUCT this plugin's;
# PRODUCT may be left out, and is then derived from the descriptor's id. Pro
# Tools files the plugin, and every session saves it, under these codes, so
# they are chosen once. Shipping an AAX also needs Avid's approval and a PACE
# signature on every build (wraptool); a developer build of Pro Tools loads
# unsigned plugins, which is how a build is tested before that.
#
# The AAX library is compiled here from the SDK's sources rather than through
# the SDK's own CMake project, which, added to someone else's build, takes over
# its install prefix and adds install rules for Avid's targets.
function(_sonore_aax_library)
  if(TARGET sonore_aax_library)
    return()
  endif()
  set(_sdk "${SONORE_AAX_SDK_ROOT}")
  file(GLOB _sources "${_sdk}/Libs/AAXLibrary/source/*.cpp")
  if(APPLE)
    list(APPEND _sources "${_sdk}/Libs/AAXLibrary/source/AAX_CAutoreleasePool.OSX.mm")
  endif()
  list(APPEND _sources "${_sdk}/Interfaces/ACF/CACFClassFactory.cpp")
  add_library(sonore_aax_library STATIC ${_sources})
  target_include_directories(sonore_aax_library PUBLIC
    "${_sdk}/Interfaces" "${_sdk}/Interfaces/ACF" "${_sdk}/Libs/AAXLibrary/include")
  target_compile_features(sonore_aax_library PUBLIC cxx_std_17)
  set_target_properties(sonore_aax_library PROPERTIES POSITION_INDEPENDENT_CODE ON)
  if(MSVC)
    # Avid's sources, Avid's warnings: not ours to fix or to fail on.
    target_compile_options(sonore_aax_library PRIVATE /W0)
  else()
    target_compile_options(sonore_aax_library PRIVATE -w)
    target_compile_options(sonore_aax_library PUBLIC -Wno-multichar)
  endif()
  if(APPLE)
    target_link_libraries(sonore_aax_library PUBLIC "-framework Cocoa")
  endif()
endfunction()

function(sonore_add_aax TARGET)
  cmake_parse_arguments(ARG "" "MANUFACTURER;PRODUCT;VERSION;BUNDLE_ID" "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_aax ${TARGET})
  if(NOT (WIN32 OR APPLE))
    message(STATUS "sonore_add_aax(${TARGET}): SKIPPED: AAX is for Pro Tools, which runs on "
                   "Windows and macOS")
    return()
  endif()
  if(NOT DEFINED SONORE_AAX_SDK_ROOT OR NOT EXISTS "${SONORE_AAX_SDK_ROOT}/Interfaces/AAX.h")
    message(STATUS "sonore_add_aax(${TARGET}): SKIPPED: no AAX SDK. Avid gives it to registered "
                   "AAX developers (developer.avid.com/aax); set SONORE_AAX_SDK_ROOT to the "
                   "unpacked folder, the one holding Interfaces/ and Libs/")
    return()
  endif()
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "sonore_add_aax(${TARGET}): SOURCES is required")
  endif()
  if(NOT ARG_MANUFACTURER)
    message(WARNING "sonore_add_aax(${TARGET}): no MANUFACTURER given, so this AAX registers "
                    "under Sonorie's code (Sonr), which every AAX built without one shares. "
                    "Pass your own four-character MANUFACTURER code.")
    set(ARG_MANUFACTURER "Sonr")
  endif()
  foreach(_k MANUFACTURER PRODUCT)
    if(ARG_${_k} AND NOT ARG_${_k} MATCHES "^[A-Za-z0-9 ]...$")
      message(FATAL_ERROR "sonore_add_aax(${TARGET}): ${_k} is four letters or digits, "
                          "got '${ARG_${_k}}'")
    endif()
  endforeach()
  if(NOT ARG_VERSION)
    set(ARG_VERSION "1.0.0")
  endif()

  _sonore_aax_library()
  add_library(${TARGET} MODULE ${ARG_SOURCES} "${SONORE_AAX_SDK_ROOT}/Interfaces/AAX_Exports.cpp")
  target_link_libraries(${TARGET} PRIVATE sonore_sdk sonore_aax_library)
  target_compile_definitions(${TARGET} PRIVATE
    SONORE_BUILD_AAX=1
    "SONORE_AAX_MANUFACTURER=\"${ARG_MANUFACTURER}\""
    "SONORE_AAX_PRODUCT=\"${ARG_PRODUCT}\"")
  set_target_properties(${TARGET} PROPERTIES
    PREFIX ""
    SUFFIX ".aaxplugin"
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)

  if(APPLE)
    set(MACOSX_BUNDLE_INFO_STRING "${ARG_VERSION}")
    set_target_properties(${TARGET} PROPERTIES
      BUNDLE TRUE
      BUNDLE_EXTENSION "aaxplugin"
      MACOSX_BUNDLE_INFO_STRING "${ARG_VERSION}"
      # Avid's template: package type TDMw, signature PTul -- what Pro Tools
      # looks for in a plug-in bundle.
      MACOSX_BUNDLE_INFO_PLIST "${SONORE_AAX_SDK_ROOT}/cmake/Info.plist.in")
    _sonore_bundle_identity(sonore_add_aax ${TARGET} "${ARG_BUNDLE_ID}" "${ARG_VERSION}")
    add_custom_command(TARGET ${TARGET} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E echo_append "TDMwPTul" > "$<TARGET_BUNDLE_DIR:${TARGET}>/Contents/PkgInfo"
      COMMENT "Writing the ${TARGET} AAX PkgInfo" VERBATIM)
    _sonore_plugin_exports(${TARGET} clap_entry ACFRegisterPlugin ACFRegisterComponent
      ACFGetClassFactory ACFCanUnloadNow ACFStartup ACFShutdown ACFGetSDKVersion)
    _sonore_adhoc_sign(${TARGET})
  else()
    # The bundle Pro Tools scans: aax/<target>.aaxplugin/Contents/x64/<binary>,
    # in a folder of its own beside the module (which already has that name),
    # ready to copy into C:\Program Files\Common Files\Avid\Audio\Plug-Ins.
    set(_bundle "$<TARGET_FILE_DIR:${TARGET}>/aax/${TARGET}.aaxplugin")
    add_custom_command(TARGET ${TARGET} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_bundle}/Contents/x64"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_bundle}/Contents/Resources"
      COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:${TARGET}>"
              "${_bundle}/Contents/x64/${TARGET}.aaxplugin"
      COMMENT "Assembling the ${TARGET} AAX bundle" VERBATIM)
  endif()
endfunction()

# ── VST2 ─────────────────────────────────────────────────────────────────────
# There is no VST2 target and there must not be one. Steinberg ENDED VST2
# licensing in October 2018: the SDK is no longer distributed, and no plugin
# licensed after that date may legally ship in VST2 form. Frameworks that
# "support VST2" support it only for holders of the pre-2018 SDK.
#
# This is a legal wall, not a missing feature, and it is encoded here so that
# nobody adds it later mistaking its absence for an oversight. Every host that
# still loads VST2 also loads VST3 or CLAP.
function(sonore_add_vst2 TARGET)
  message(FATAL_ERROR
          "sonore_add_vst2(${TARGET}): VST2 is deliberately unsupported. Steinberg ended "
          "VST2 licensing in October 2018 and no longer distributes the SDK, so a plugin "
          "licensed after that date cannot legally ship as VST2. Use VST3 or CLAP.")
endfunction()

# ── sonore_add_auv3(<target> SOURCES a.cpp [...] SUBTYPE Abcd MANUFACTURER Manu [...]) ──
# An Audio Unit v3: the plugin as an APP EXTENSION (<target>.appex) inside the
# application that ships it, which is the only kind of plugin iOS loads and
# the only kind the Mac App Store takes. Mac hosts load it beside AUv2.
#
#   sonore_add_auv3(MyPluginAUv3 SOURCES plugin.cpp
#     SUBTYPE "Mypl" MANUFACTURER "Manu" TYPE aufx VENDOR "My Company"
#     NAME "My Plugin" BUNDLE_ID com.mycompany.myplugin VERSION 1.2.0
#     [CONTAINER MyPluginApp])
#
# The plugin is compiled on its own here, with SONORE_BUILD_AUV3 (formats.h
# then includes auv3_wrapper.h): AUv3 links AVFoundation, CoreAudioKit and
# WebKit, which no other format should drag into a host. The identity is the
# AUv2 helper's -- the same four-character codes, the same version integer the
# registrar caches by -- and a product shipping both formats gives each its
# own SUBTYPE, or a host sees one component twice.
#
# The extension goes inside CONTAINER, an app target of the caller's, or
# else inside a small app built here (<target>Container, named <target>.app):
# on macOS one alert saying the plugin is installed. On iOS the app is the
# plugin's own (CONTAINER, required there). The extension is signed AD HOC
# with the sandbox entitlement an Audio Unit extension needs, then the app
# around it; shipping to other people needs a Developer ID (macOS) or a
# provisioning profile (iOS) instead, which this does not replace.
function(sonore_add_auv3 TARGET)
  cmake_parse_arguments(ARG "" "SUBTYPE;MANUFACTURER;TYPE;VERSION;NAME;VENDOR;BUNDLE_ID;CONTAINER;MIN_MACOS;MIN_IOS"
                        "SOURCES" ${ARGN})
  _sonore_check_args(sonore_add_auv3 ${TARGET})
  if(NOT APPLE)
    return()
  endif()
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "sonore_add_auv3(${TARGET}): SOURCES is required -- the extension compiles the plugin "
                        "on its own, with SONORE_BUILD_AUV3")
  endif()
  if(NOT ARG_VERSION)
    set(ARG_VERSION "1.0.0")
  endif()
  if(NOT ARG_VERSION MATCHES "^[0-9]+(\\.[0-9]+)?(\\.[0-9]+)?$")
    message(FATAL_ERROR "sonore_add_auv3(${TARGET}): VERSION must be major.minor.patch, got '${ARG_VERSION}'")
  endif()
  _sonore_au_version_int(SONORE_AUV3_VERSION_INT "${ARG_VERSION}")
  set(SONORE_AUV3_VERSION "${ARG_VERSION}")
  set(_missing)
  foreach(_k SUBTYPE MANUFACTURER VENDOR)
    if(NOT ARG_${_k})
      list(APPEND _missing ${_k})
    endif()
  endforeach()
  if(_missing)
    string(REPLACE ";" ", " _missing "${_missing}")
    message(WARNING "sonore_add_auv3(${TARGET}): no ${_missing} given, so this AUv3 registers with "
                    "Sonorie's defaults (subtype Snr3, manufacturer Sonr), which every AUv3 built without "
                    "them shares. Pass your own four-character SUBTYPE and MANUFACTURER and your VENDOR.")
  endif()
  if(NOT ARG_SUBTYPE)
    set(ARG_SUBTYPE "Snr3")
  endif()
  if(NOT ARG_MANUFACTURER)
    set(ARG_MANUFACTURER "Sonr")
  endif()
  if(NOT ARG_VENDOR)
    set(ARG_VENDOR "Sonorie")
  endif()
  if(NOT ARG_NAME)
    set(ARG_NAME "${TARGET}")
  endif()
  if(NOT ARG_BUNDLE_ID)
    set(ARG_BUNDLE_ID "com.sonorie.${TARGET}")
  endif()
  if(NOT ARG_TYPE)
    set(ARG_TYPE "aufx")
  endif()
  if(NOT ARG_MIN_MACOS)
    set(ARG_MIN_MACOS "11.0")
  endif()
  if(NOT ARG_MIN_IOS)
    set(ARG_MIN_IOS "15.0")
  endif()
  foreach(_k SUBTYPE MANUFACTURER)
    string(LENGTH "${ARG_${_k}}" _len)
    if(NOT _len EQUAL 4)
      message(FATAL_ERROR "sonore_add_auv3(${TARGET}): ${_k} must be exactly four characters, got '${ARG_${_k}}'")
    endif()
  endforeach()
  # What hosts sort the plugin under: the tags Apple's own units carry.
  if(ARG_TYPE STREQUAL "aumu")
    set(_tag "Synthesizer")
  elseif(ARG_TYPE STREQUAL "aumi")
    set(_tag "MIDI")
  else()
    set(_tag "Effects")
  endif()
  # The principal class the plist names. Fixed when the plist is written, so
  # it carries the codes and the target: two different products loaded in one
  # process (a Mac host loading extensions in process) never share one.
  string(MAKE_C_IDENTIFIER "SonoreAUv3_${ARG_MANUFACTURER}${ARG_SUBTYPE}_${TARGET}" _factory)

  set(_ios FALSE)
  if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(_ios TRUE)
  endif()

  # ── The extension ──
  add_executable(${TARGET} MACOSX_BUNDLE ${ARG_SOURCES})
  target_link_libraries(${TARGET} PRIVATE sonore_sdk
    "-framework Foundation" "-framework AudioToolbox" "-framework AVFoundation"
    "-framework CoreAudioKit" "-framework CoreMIDI" "-framework CoreFoundation" "-framework WebKit" objc)
  if(_ios)
    target_link_libraries(${TARGET} PRIVATE "-framework UIKit" "-framework CoreGraphics")
  else()
    target_link_libraries(${TARGET} PRIVATE "-framework AppKit" "-framework CoreAudio" "-framework AudioUnit")
  endif()
  target_compile_definitions(${TARGET} PRIVATE SONORE_BUILD_AUV3=1
    "SONORE_AUV3_FACTORY_CLASS=\"${_factory}\"")
  # An extension's entry point is NSExtensionMain, which instantiates the
  # principal class; -fapplication-extension holds the binary to the APIs an
  # extension may call.
  target_compile_options(${TARGET} PRIVATE -fapplication-extension)
  target_link_options(${TARGET} PRIVATE -fapplication-extension "LINKER:-e,_NSExtensionMain")
  set(_appex_id "${ARG_BUNDLE_ID}.auv3")
  set(SONORE_AUV3_EXECUTABLE "${TARGET}")
  _sonore_xml_escape(SONORE_AUV3_DISPLAY_NAME "${ARG_NAME}")
  _sonore_xml_escape(SONORE_AUV3_VENDOR "${ARG_VENDOR}")
  _sonore_xml_escape(SONORE_AUV3_BUNDLE_ID "${_appex_id}")
  _sonore_xml_escape(SONORE_AUV3_TYPE "${ARG_TYPE}")
  _sonore_xml_escape(SONORE_AUV3_SUBTYPE "${ARG_SUBTYPE}")
  _sonore_xml_escape(SONORE_AUV3_MANUFACTURER "${ARG_MANUFACTURER}")
  set(SONORE_AUV3_FACTORY_CLASS "${_factory}")
  set(SONORE_AUV3_TAG "${_tag}")
  if(_ios)
    _sonore_ios_platform(_platform)
    set(SONORE_AUV3_PLATFORM_KEYS
        "  <key>MinimumOSVersion</key>\n  <string>${ARG_MIN_IOS}</string>\n  <key>CFBundleSupportedPlatforms</key>\n  <array>\n    <string>${_platform}</string>\n  </array>\n  <key>UIDeviceFamily</key>\n  <array>\n    <integer>1</integer>\n    <integer>2</integer>\n  </array>")
  else()
    set(SONORE_AUV3_PLATFORM_KEYS "  <key>LSMinimumSystemVersion</key>\n  <string>${ARG_MIN_MACOS}</string>")
  endif()
  configure_file("${SONORE_SDK_DIR}/cmake/AUv3-Info.plist.in"
                 "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}-Info.plist" @ONLY)
  set_target_properties(${TARGET} PROPERTIES
    BUNDLE_EXTENSION "appex"
    XCODE_PRODUCT_TYPE "com.apple.product-type.app-extension"
    MACOSX_BUNDLE_GUI_IDENTIFIER "${_appex_id}"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${TARGET}-Info.plist")

  # ── The app it ships in ──
  if(ARG_CONTAINER)
    set(_container ${ARG_CONTAINER})
  elseif(_ios)
    message(FATAL_ERROR "sonore_add_auv3(${TARGET}): on iOS the extension ships inside the plugin's app; "
                        "pass CONTAINER <target> naming a sonore_add_standalone() target")
  else()
    set(_container ${TARGET}Container)
    add_executable(${_container} MACOSX_BUNDLE "${SONORE_SDK_DIR}/cmake/auv3_container_main.cpp")
    target_compile_features(${_container} PRIVATE cxx_std_17)
    target_link_libraries(${_container} PRIVATE "-framework AppKit" "-framework Foundation" objc)
    target_compile_definitions(${_container} PRIVATE "SONORE_AUV3_CONTAINER_TITLE=\"${ARG_NAME}\"")
    set(SONORE_AUV3_CONTAINER_EXECUTABLE "${TARGET}")
    _sonore_xml_escape(SONORE_AUV3_CONTAINER_ID "${ARG_BUNDLE_ID}")
    set(SONORE_AUV3_MIN_MACOS "${ARG_MIN_MACOS}")
    configure_file("${SONORE_SDK_DIR}/cmake/AUv3-Container-Info.plist.in"
                   "${CMAKE_CURRENT_BINARY_DIR}/${_container}-Info.plist" @ONLY)
    set_target_properties(${_container} PROPERTIES
      OUTPUT_NAME "${TARGET}"
      MACOSX_BUNDLE_GUI_IDENTIFIER "${ARG_BUNDLE_ID}"
      MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/${_container}-Info.plist")
  endif()
  add_dependencies(${_container} ${TARGET})
  if(_ios)
    set(_plugins "$<TARGET_BUNDLE_DIR:${_container}>/PlugIns")
  else()
    set(_plugins "$<TARGET_BUNDLE_DIR:${_container}>/Contents/PlugIns")
  endif()

  # Signed inside out: the extension with its entitlement, copied into the
  # app, then the app around it. A cross build with no codesign leaves both
  # to its own signer, as _sonore_adhoc_sign does.
  find_program(SONORE_CODESIGN codesign)
  if(SONORE_CODESIGN)
    add_custom_command(TARGET ${TARGET} POST_BUILD
      COMMAND "${SONORE_CODESIGN}" --force --sign - --timestamp=none
              --entitlements "${SONORE_SDK_DIR}/cmake/AUv3.entitlements" "$<TARGET_BUNDLE_DIR:${TARGET}>"
      COMMENT "Ad-hoc signing the ${TARGET} extension" VERBATIM)
  else()
    message(STATUS "Sonore: no codesign on this machine (cross build) -- ${TARGET} is left for the builder to sign")
  endif()
  add_custom_command(TARGET ${_container} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${_plugins}/${TARGET}.appex"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_plugins}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "$<TARGET_BUNDLE_DIR:${TARGET}>" "${_plugins}/${TARGET}.appex"
    COMMENT "Embedding ${TARGET}.appex in ${_container}" VERBATIM)
  if(SONORE_CODESIGN)
    add_custom_command(TARGET ${_container} POST_BUILD
      COMMAND "${SONORE_CODESIGN}" --force --sign - --timestamp=none "$<TARGET_BUNDLE_DIR:${_container}>"
      COMMENT "Ad-hoc signing ${_container} around its extension" VERBATIM)
  endif()
endfunction()

# ── ARA (Audio Random Access) ────────────────────────────────────────────────
# Celemony's ARA SDK is APACHE 2.0: permissive, and compatible with everything
# this SDK stands for. So unlike AAX, ARA is not blocked by anyone's lawyers:
# it is simply a large API that only earns its keep for a plugin that reads and
# writes the host's TIMELINE (Melodyne's category: pitch correction, stem
# separation, transcription). A saturator or a synth has nothing to say to it.
#
# The reason it is a hook rather than an implementation is verification, not
# licensing: an ARA plugin can only be proven inside an ARA host (Studio One,
# Logic, Cakewalk), and shipping thousands of lines nobody can run is how the
# two macOS bugs in this SDK's history got written. Implement it when there is
# a plugin type that needs it AND a host to prove it in.
function(sonore_add_ara TARGET)
  if(NOT DEFINED SONORE_ARA_SDK_ROOT OR NOT EXISTS "${SONORE_ARA_SDK_ROOT}")
    message(STATUS "sonore_add_ara(${TARGET}): SKIPPED: the ARA SDK (Apache 2.0, "
                   "github.com/Celemony/ARA_SDK) is not present. It matters only for "
                   "timeline-aware plugins; set SONORE_ARA_SDK_ROOT when building one.")
    return()
  endif()
  message(FATAL_ERROR "sonore_add_ara(${TARGET}): SONORE_ARA_SDK_ROOT is set but the ARA "
                      "binding is not implemented yet. Implement it against the SDK, and "
                      "prove it in a real ARA host before shipping.")
endfunction()

# ── sonore_enable_hosting(<target>) ──────────────────────────────────────────
# A program that LOADS plugins with sonore/host.h -- CLAP, VST3 and LV2, scanned,
# cached and run in a graph. CLAP hosting needs nothing more than sonore_sdk;
# VST3 and LV2 hosting are compiled in only where their C headers can be found
# (host.h asks __has_include), and sonore_sdk does not put them on the path, so
# a program that linked it alone hosted CLAP and quietly found no VST3 or LV2
# plugin at all. This adds both, from the source tree or an installed SDK, and
# the loader library host.h opens modules with.
function(sonore_enable_hosting TARGET)
  target_include_directories(${TARGET} PRIVATE
    "${SONORE_SDK_DIR}/third_party/vst3" "${SONORE_SDK_DIR}/third_party/lv2/include")
  if(UNIX)
    target_link_libraries(${TARGET} PRIVATE ${CMAKE_DL_LIBS})
  endif()
endfunction()

# ── ASIO ─────────────────────────────────────────────────────────────────────
# Built in, and has been since audio_asio.h: the standalone talks to ASIO
# drivers through the COM vtable it declares itself, without Steinberg's SDK
# (see that header for what it contains and why). Every Windows standalone
# offers ASIO next to WASAPI already, so there is nothing to enable.
#
# Kept so projects that call it still configure. It used to say ASIO was
# absent and WASAPI the only output -- false since audio_asio.h landed -- and
# to FAIL the configure if SONORE_ASIO_SDK_ROOT was set, claiming the backend
# "is not implemented yet".
function(sonore_enable_asio TARGET)
  if(NOT WIN32)
    return()
  endif()
  message(STATUS "sonore_enable_asio(${TARGET}): nothing to do -- ASIO is built into every "
                 "Windows standalone (sonore/audio_asio.h), no Steinberg SDK needed")
endfunction()
