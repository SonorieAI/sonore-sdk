# SPDX-License-Identifier: Apache-2.0
# What the helpers put on the targets, those of a system this computer is not
# too: the projects below only configure, told that they are Android or a Mac,
# and read their targets' properties back.
#
#   * An Android app is two targets, and the page of UI_DIR went on the shell
#     program alone: the APK opened without it.
#   * A Mac's CLAP and VST3 were com.sonorie.<target>, with no version, whatever
#     the project gave.
#   * A definition or a library put on an LV2, an Android app or a
#     sonore_add_plugin() target did not reach every compile of its source, or
#     none; and a link option not every format, or half of one.
#   * A version of two numbers, project(... VERSION 1.1), was code 1 on Android
#     and an error on a Mac.
#   * The web view's loader was this computer's kind, not the plugin's.
#   * A plugin that calls a function nobody defines was built on Linux, and no
#     host loaded it. (These are built, and on Linux alone.)
#   * And what the SDK's own target brings: the threads library where the C
#     library has no threads, and Android's 16 KB pages.
#
#   cmake -DSDK=<sdk dir> -DWORK=<scratch dir> -DGEN=<generator>
#         [-DPLATFORM=<x64>] [-DTOOLSET=<ClangCL>] -P helper_targets.cmake

cmake_minimum_required(VERSION 3.21)
foreach(arg SDK WORK GEN)
  if(NOT DEFINED ${arg})
    message(FATAL_ERROR "helper_targets.cmake needs -D${arg}=...")
  endif()
endforeach()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/ui")
file(WRITE "${WORK}/ui/index.html" "<!doctype html>")
file(WRITE "${WORK}/plugin.cpp" "")
file(WRITE "${WORK}/CMakeLists.txt" "cmake_minimum_required(VERSION 3.21)
project(HelperTargets LANGUAGES CXX)
set(SONORE_SDK_DIR \"${SDK}\")
include(\"${SDK}/cmake/SonoreSDKHelpers.cmake\")
add_library(sonore_sdk INTERFACE)
foreach(system WIN32 UNIX APPLE ANDROID)
  set(\${system} FALSE)
endforeach()
set(\${AS} TRUE)
include(as.cmake)
")
set(configure "${CMAKE_COMMAND}" -E env --unset=ANDROID_HOME --unset=ANDROID_SDK_ROOT
    "${CMAKE_COMMAND}" -S "${WORK}" -G "${GEN}")
if(PLATFORM)
  list(APPEND configure -A "${PLATFORM}")
endif()
if(TOOLSET)
  list(APPEND configure -T "${TOOLSET}")
endif()
# Every "<target> <property> <expected>" line of `wanted`, of a project that
# is `calls` on `system`; what it printed goes in `said`.
function(_targets_of system calls wanted)
  file(WRITE "${WORK}/as.cmake" "${calls}
foreach(line IN ITEMS ${wanted})
  string(REPLACE \" \" \";\" line \"\${line}\")
  list(GET line 0 target)
  list(GET line 1 property)
  list(GET line 2 expected)
  get_target_property(is \${target} \${property})
  if(NOT is MATCHES \"\${expected}\")
    message(FATAL_ERROR \"WRONG \${property} of \${target} is \${is}, not \${expected}\")
  endif()
endforeach()
message(STATUS \"all as wanted\")
")
  execute_process(COMMAND ${configure} -B "${WORK}/${system}" "-DAS=${system}"
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(NOT out MATCHES "all as wanted")
    message(FATAL_ERROR "on ${system}, after ${calls} (${rc}):\n${out}")
  endif()
  string(REGEX REPLACE "[ \r\n]+" " " out "${out}") # wrapped where CMake likes
  set(said "${out}" PARENT_SCOPE)
endfunction()

_targets_of(ANDROID "sonore_add_standalone(OneApp SOURCES plugin.cpp UI_DIR ui UI_ENTRY index.html)
sonore_add_standalone(TwoApp SOURCES plugin.cpp)
sonore_add_ui(TwoApp DIR ui ENTRY index.html)"
  "\"OneApp COMPILE_DEFINITIONS SONORE_UI_ASSETS_HEADER\"
   \"OneAppActivity COMPILE_DEFINITIONS SONORE_UI_ASSETS_HEADER\"
   \"TwoApp COMPILE_DEFINITIONS SONORE_UI_ASSETS_HEADER\"
   \"TwoAppActivity COMPILE_DEFINITIONS SONORE_UI_ASSETS_HEADER\"")

set(id MACOSX_BUNDLE_GUI_IDENTIFIER)
_targets_of(APPLE "sonore_add_plugin(One SOURCES plugin.cpp CLAP One VST3 OneVST3 AU_BUNDLE_ID com.acme.one VERSION 1.2.3)
sonore_add_plugin(Two SOURCES plugin.cpp CLAP Two VST3 TwoVST3 BUNDLE_ID com.acme.two)
sonore_add_clap(Three SOURCES plugin.cpp BUNDLE_ID com.acme.three VERSION 3.0.0)"
  "\"One ${id} ^com[.]acme[.]one[.]clap$\" \"One MACOSX_BUNDLE_BUNDLE_VERSION ^1[.]2[.]3$\"
   \"One MACOSX_BUNDLE_SHORT_VERSION_STRING ^1[.]2[.]3$\"
   \"OneVST3 ${id} ^com[.]acme[.]one[.]vst3$\" \"OneVST3 MACOSX_BUNDLE_BUNDLE_VERSION ^1[.]2[.]3$\"
   \"Two ${id} ^com[.]acme[.]two[.]clap$\" \"TwoVST3 ${id} ^com[.]acme[.]two[.]vst3$\"
   \"Three ${id} ^com[.]acme[.]three$\" \"Three MACOSX_BUNDLE_SHORT_VERSION_STRING ^3[.]0[.]0$\"")
if(said MATCHES "no BUNDLE_ID given")
  message(FATAL_ERROR "a project that gives its BUNDLE_ID was warned that it does not:\n${said}")
endif()
_targets_of(APPLE "sonore_add_vst3(Four SOURCES plugin.cpp)" "\"Four ${id} ^com[.]sonorie[.]Four$\"")
if(NOT said MATCHES "no BUNDLE_ID given")
  message(FATAL_ERROR "a bundle under Sonorie's default identifier was made without a word:\n${said}")
endif()

# ── A setting put on the target a project names is on every compile of it ──
# Every name of `on` has what is put on `named` after the call, as the build
# files are written with it; and none has what is the helpers' own: the format
# that target is, or the header of a page made for it, which is missing here.
# The names after `on` compile nothing, and link the library themselves: through
# the object of the plugin alone they would miss the code of an OBJECT library.
function(_settings_reach system calls named on)
  file(WRITE "${WORK}/as.cmake" "${calls}
add_library(core_library INTERFACE)
target_compile_definitions(core_library INTERFACE FROM_CORE=1)
target_link_libraries(${named} PRIVATE debug core_library optimized core_library)
target_compile_definitions(${named} PRIVATE EDITION=1 [==[NAMED=\"a, b\"]==])
target_include_directories(${named} PRIVATE \"\${CMAKE_CURRENT_SOURCE_DIR}/the headers\")
target_compile_options(${named} PRIVATE -DOPTION=1)
target_link_directories(${named} PRIVATE \"\${CMAKE_CURRENT_SOURCE_DIR}/the libraries\")
target_link_options(${named} PRIVATE -linking=1 -Wl,-Map=one.map -Wl,-map,one.map /PDB:one.pdb)
foreach(t ${on} ${ARGN})
  file(GENERATE OUTPUT \"\${CMAKE_BINARY_DIR}/\${t}.\$<CONFIG>.txt\" CONTENT \"
\$<TARGET_PROPERTY:\${t},COMPILE_DEFINITIONS>
\$<TARGET_PROPERTY:\${t},INCLUDE_DIRECTORIES>
\$<TARGET_PROPERTY:\${t},COMPILE_OPTIONS>
\$<TARGET_PROPERTY:\${t},LINK_DIRECTORIES>
\$<TARGET_PROPERTY:\${t},LINK_OPTIONS>
\$<TARGET_GENEX_EVAL:\${t},\$<TARGET_PROPERTY:\${t},LINK_LIBRARIES>>\")
endforeach()
")
  file(REMOVE_RECURSE "${WORK}/${system}")
  execute_process(COMMAND ${configure} -B "${WORK}/${system}" "-DAS=${system}"
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "on ${system}, after ${calls} (${rc}):\n${out}")
  endif()
  foreach(t IN LISTS on ARGN)
    file(GLOB written "${WORK}/${system}/${t}.*.txt")
    if(NOT written)
      message(FATAL_ERROR "nothing was written about ${t}:\n${out}")
    endif()
    list(GET written 0 written)
    file(READ "${written}" has)
    set(all "EDITION=1" "NAMED=\"a, b\"" "FROM_CORE=1" "/the headers" "-DOPTION=1" "/the libraries" "core_library"
            "-linking=1")
    if(NOT t IN_LIST on)
      set(all "core_library" "-linking=1")
    endif()
    foreach(wanted IN LISTS all)
      string(FIND "${has}" "${wanted}" at)
      if(at EQUAL -1 OR has MATCHES "[$]<")
        message(FATAL_ERROR "on ${system}, after ${calls}\n${wanted} on ${named} did not reach ${t}, which has:${has}")
      endif()
    endforeach()
    # A file the linker writes is one target's, and so is what a module exports.
    string(REGEX MATCHALL "version-script|exported_symbols_list" exports "${has}")
    list(LENGTH exports exports)
    if(NOT t STREQUAL named AND (has MATCHES "one[.](map|pdb)" OR exports GREATER 1))
      message(FATAL_ERROR "${t} was given what is ${named}'s own alone:${has}")
    endif()
    if(t MATCHES "AAX|AUv3" AND has MATCHES "SONORE_BUILD_VST3")
      message(FATAL_ERROR "${t} is built as a VST3 too, because ${named} is one:${has}")
    endif()
    if(has MATCHES "SONORE_UI_ASSETS_HEADER=\"[^\"]*/sonore_ui/([^\"/]*)/" AND NOT CMAKE_MATCH_1 STREQUAL t)
      message(FATAL_ERROR "${t} includes the page made for ${CMAKE_MATCH_1}")
    endif()
  endforeach()
endfunction()
_settings_reach(UNIX "sonore_add_lv2(One SOURCES plugin.cpp)
sonore_add_ui(One DIR ui ENTRY index.html)" One "One;One_ttlgen")
_settings_reach(UNIX "sonore_add_plugin(One SOURCES plugin.cpp CLAP One VST3 OneVST3 LV2 OneLV2 UI_DIR ui)" One "One_objects"
  OneVST3 OneLV2 OneLV2_ttlgen)
_settings_reach(APPLE "sonore_add_plugin(One SOURCES plugin.cpp CLAP One AUV3 OneAUv3 BUNDLE_ID com.acme.one
  AU_SUBTYPE Oneo AU_MANUFACTURER Manu AU_VENDOR V)" One "One_objects;OneAUv3")
# Avid's SDK is not here: files of the names the helper takes from it.
foreach(f Interfaces/AAX.h Interfaces/AAX_Exports.cpp Interfaces/ACF/CACFClassFactory.cpp)
  file(WRITE "${WORK}/aax/${f}" "")
endforeach()
_settings_reach(WIN32 "set(SONORE_AAX_SDK_ROOT \"${WORK}/aax\")
sonore_add_plugin(One SOURCES plugin.cpp VST3 One AAX OneAAX AAX_MANUFACTURER Manu UI_DIR ui)" One "One_objects;OneAAX")
_settings_reach(ANDROID "sonore_add_standalone(One SOURCES plugin.cpp UI_DIR ui)" One "One;OneActivity")
_targets_of(UNIX "sonore_add_plugin(One SOURCES plugin.cpp CLAP One VST3 OneVST3)
sonore_add_ui(One DIR ui ENTRY index.html)"
  "\"One_objects COMPILE_DEFINITIONS SONORE_UI_ASSETS_HEADER=.*/One_objects/\"")

# ── A link option in two words is forwarded whole or not at all ──
# The name of a map file went no further than its own target, and the -Xlinker
# in front of it did: it took the next word of the VST3's link line, -shared.
# What is no half of such a pair still goes to every format.
file(WRITE "${WORK}/as.cmake" "function(_forwards name wanted)
  sonore_add_plugin(\${name} SOURCES plugin.cpp CLAP \${name} VST3 \${name}VST3)
  target_link_options(\${name} PRIVATE \${ARGN})
  file(GENERATE OUTPUT \"\${CMAKE_BINARY_DIR}/\${name}.\$<CONFIG>.txt\"
    CONTENT \"\${wanted}\n\$<FILTER:\$<TARGET_PROPERTY:\${name}VST3,LINK_OPTIONS>,EXCLUDE,VST3_exports|^-Wl.-Bsymbolic$|^-Wl.-z.defs$>\")
endfunction()
_forwards(MapWord \"-fsanitize=undefined\" -fsanitize=undefined -Xlinker -Map=one.map)
_forwards(ScriptWord \"\" -Xlinker --version-script=one.map)
_forwards(SymbolicWord \"--coverage\" -Xlinker -Bsymbolic --coverage)
_forwards(PdbWord \"\" -Xlinker /PDB:one.pdb)
_forwards(CommaWords \"-pthread\" -Wl,-Map -Wl,one.map -pthread)
_forwards(ListWords \"LINKER:-dead_strip\" -exported_symbols_list one.txt LINKER:-dead_strip)
_forwards(PrefixedWords \"SHELL:-Xlinker --gc-sections\" LINKER:-Map LINKER:one.map \"SHELL:-Xlinker --gc-sections\")
_forwards(ShellWords \"LINKER:SHELL:-z now\" \"SHELL:-Xlinker -map\" \"SHELL:-Xlinker one.map\" \"LINKER:SHELL:-z now\")
_forwards(Harmless \"-Xlinker;--as-needed;-Wl,-z;-Wl,defs\" -Xlinker --as-needed -Wl,-z -Wl,defs)
_forwards(OneItem \"-Xlinker;--as-needed\" \"SHELL:-Xlinker -Map=one.map\" LINKER:-Map=one.map -Wl,-Map=/a/my-map -Xlinker --as-needed)
_forwards(ForMsvc \"/OPT:REF\" /PDB:one.pdb /OPT:REF /MAP:one.map)
")
file(REMOVE_RECURSE "${WORK}/UNIX")
execute_process(COMMAND ${configure} -B "${WORK}/UNIX" "-DAS=UNIX"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "the link options in two words (${rc}):\n${out}")
endif()
foreach(name MapWord ScriptWord SymbolicWord PdbWord CommaWords ListWords PrefixedWords ShellWords Harmless OneItem ForMsvc)
  file(GLOB written "${WORK}/UNIX/${name}.*.txt")
  list(GET written 0 written)
  file(READ "${written}" is)
  string(REGEX MATCH "^([^\n]*)\n(.*)$" is "${is}")
  set(wanted "${CMAKE_MATCH_1}")
  set(is "${CMAKE_MATCH_2}")
  if(NOT is STREQUAL wanted)
    message(FATAL_ERROR "${name}: the VST3 is linked with \"${is}\", not \"${wanted}\"")
  endif()
endforeach()

# ── A function that nobody defines ──
# Neither the CLAP nor the VST3 of a plugin that calls one links. The others
# here have a reason to: the function is in a library, or is weak, or the
# project leaves it to the host (-z undefs) or builds with a sanitizer, said on
# the plugin, on what it links, or for the folder, and after the helper ran.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
  set(linked "${WORK}/linked")
  file(WRITE "${linked}/plugin.cpp" [==[
extern "C" int somewhere() CALLED_AS;
#define EXPORTED extern "C" __attribute__((visibility("default")))
EXPORTED int clap_entry() { return somewhere ? somewhere() : 0; }
EXPORTED void GetPluginFactory() {}
EXPORTED void ModuleEntry() {}
EXPORTED void ModuleExit() {}
]==])
  file(WRITE "${linked}/library.cpp" "extern \"C\" int somewhere() { return 1; }\n")
  file(WRITE "${linked}/CMakeLists.txt" [==[
cmake_minimum_required(VERSION 3.21)
project(Linked LANGUAGES CXX)
set(SONORE_SDK_DIR "${SDK}")
include("${SDK}/cmake/SonoreSDKHelpers.cmake")
add_library(sonore_sdk INTERFACE)
add_library(library STATIC library.cpp)
set_target_properties(library PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(to_the_host INTERFACE)
target_link_options(to_the_host INTERFACE -Wl,-z,undefs)
add_library(sanitized INTERFACE)
target_compile_options(sanitized INTERFACE "$<$<COMPILE_LANGUAGE:CXX>:-fsanitize=undefined>")
add_library(settings INTERFACE)
target_link_libraries(settings INTERFACE "$<1:sanitized>")
function(_plugins name called)
  sonore_add_plugin(${name} SOURCES plugin.cpp CLAP ${name} VST3 ${name}VST3)
  target_compile_definitions(${name} PRIVATE "CALLED_AS=${called}")
endfunction()
_plugins(Missing "")
set_target_properties(Missing MissingVST3 PROPERTIES EXCLUDE_FROM_ALL ON)
_plugins(Weak "__attribute__((weak))")
_plugins(Library "")
add_library(imported INTERFACE IMPORTED)
target_link_libraries(Library PRIVATE imported library)
_plugins(Host "")
target_link_options(Host PRIVATE -Wl,-z,undefs)
_plugins(HostsLibrary "")
target_link_libraries(HostsLibrary PRIVATE to_the_host)
_plugins(OneOfTwo "")
target_link_options(OneOfTwoVST3 PRIVATE -Wl,-z,undefs)
set_target_properties(OneOfTwo PROPERTIES EXCLUDE_FROM_ALL ON)
_plugins(Sanitized "")
target_link_libraries(Sanitized PRIVATE settings)
_plugins(Traced "")
target_compile_options(Traced PRIVATE -fsanitize-coverage=trace-pc)
add_subdirectory(folder)
add_subdirectory(compiler)
]==])
  file(WRITE "${linked}/folder/CMakeLists.txt" [==[
sonore_add_clap(Folder SOURCES ../plugin.cpp)
target_compile_definitions(Folder PRIVATE CALLED_AS=)
set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -Wl,-z,undefs")
]==])
  # As CXX="g++ -fsanitize=undefined" sets it.
  file(WRITE "${linked}/compiler/CMakeLists.txt" [==[
sonore_add_clap(Compiler SOURCES ../plugin.cpp)
target_compile_definitions(Compiler PRIVATE CALLED_AS=)
set(CMAKE_CXX_COMPILER_ARG1 "-fsanitize=undefined")
]==])
  execute_process(COMMAND "${CMAKE_COMMAND}" -S "${linked}" -B "${linked}/build" -G "${GEN}" "-DSDK=${SDK}"
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(rc EQUAL 0)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${linked}/build"
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  endif()
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "a plugin that may leave a function to the host, or that lacks none, did not build (${rc}):\n${out}")
  endif()
  set(undefinedNote "; a function that nobody defines does not link")
  foreach(t Missing MissingVST3 OneOfTwo)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${linked}/build" --target ${t}
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
    if(rc EQUAL 0 OR NOT out MATCHES "undefined reference to `?somewhere|undefined symbol: somewhere")
      message(FATAL_ERROR "${t} calls a function that nobody defines, and its link said (${rc}):\n${out}")
    endif()
  endforeach()
endif()

# ── A version with fewer numbers than three ──
file(WRITE "${WORK}/codes.cmake" "include(\"${SDK}/cmake/SonoreSDKHelpers.cmake\")
foreach(v 1.0.0=1000000 1.2.3=1002003 1.1=1001000 2=2000000 0=1 1.2.0.5=1002000 1.2.0-beta=1002000)
  string(REPLACE \"=\" \";\" v \"\${v}\")
  list(GET v 0 version)
  list(GET v 1 expected)
  _sonore_android_version_code(code \"\${version}\")
  if(NOT code EQUAL expected)
    message(FATAL_ERROR \"Android's code of \${version} is \${code}, not \${expected}\")
  endif()
endforeach()
")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${WORK}/codes.cmake"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
string(REGEX MATCHALL "VERSION is \"" warned "${out}")
if(NOT rc EQUAL 0 OR NOT warned STREQUAL "VERSION is \";VERSION is \"")
  message(FATAL_ERROR "the version codes, with a word about 1.2.0.5 and 1.2.0-beta alone (${rc}):\n${out}")
endif()
_targets_of(APPLE "sonore_add_au(Five SOURCES plugin.cpp SUBTYPE Five MANUFACTURER Manu VENDOR V VERSION 1.1)"
  "\"Five BUNDLE TRUE\"")
file(READ "${WORK}/APPLE/Five-Info.plist" plist)
if(NOT plist MATCHES "<integer>65792</integer>" OR NOT plist MATCHES "<string>1[.]1</string>")
  message(FATAL_ERROR "an Audio Unit of version 1.1 is not registered as that:\n${plist}")
endif()

# ── The web view's loader ──
# The package's folders stand in for it, so that nothing is downloaded.
set(webview "${WORK}/webview2")
file(WRITE "${webview}/1/build/native/include/WebView2.h" "")
foreach(arch x64 arm64 x86)
  file(WRITE "${webview}/1/build/native/${arch}/WebView2LoaderStatic.lib" "")
endforeach()
# A script has no targets, so the commands that make one do nothing.
file(WRITE "${WORK}/loader.cmake" "cmake_minimum_required(VERSION 3.21)
set(SONORE_WEBVIEW2_VERSION 1)
set(SONORE_WEBVIEW2_DIR \"${webview}\")
foreach(command add_library target_include_directories target_link_libraries target_compile_definitions)
  function(\${command})
  endfunction()
endforeach()
# this computer, what the compiler says it is for, -A, the pointer's size, the loader
foreach(line ARM64,x64,x64,8,x64 ARM64,x64,,8,x64 AMD64,ARM64,,8,arm64 AMD64,ARM64,ARM64,8,arm64
             ARM64,ARM64,,8,arm64 AMD64,x64,x64,8,x64 AMD64,,,8,x64 ARM64,,,8,arm64
             AMD64,ARM64EC,ARM64EC,8,x64 AMD64,X86,Win32,4,x86)
  string(REPLACE \",\" \";\" is \"\${line}\")
  list(GET is 0 CMAKE_SYSTEM_PROCESSOR)
  list(GET is 1 CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
  list(GET is 2 CMAKE_GENERATOR_PLATFORM)
  list(GET is 3 CMAKE_SIZEOF_VOID_P)
  list(GET is 4 loader)
  include(\"${SDK}/cmake/FetchWebView2.cmake\")
  if(NOT _wv2_lib MATCHES \"/native/\${loader}/WebView2LoaderStatic[.]lib$\")
    message(FATAL_ERROR \"for \${line} the loader is \${_wv2_lib}\")
  endif()
endforeach()
")
execute_process(COMMAND "${CMAKE_COMMAND}" -P "${WORK}/loader.cmake"
                RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "the web view's loader is not the plugin's kind (${rc}):\n${out}")
endif()

# ── What the SDK's own target brings ──
# Added in one folder and used in the one beside it. Told that the C library
# has no threads, as before glibc 2.34, which only a system with pthreads
# can be; and that it is Android.
file(WRITE "${WORK}/whole/CMakeLists.txt" "cmake_minimum_required(VERSION 3.21)
project(Whole LANGUAGES CXX)
set(SONORE_GUI OFF)
if(AS_ANDROID)
  set(WIN32 FALSE)
  set(APPLE FALSE)
  set(UNIX TRUE)
  set(ANDROID TRUE)
endif()
add_subdirectory(framework)
add_subdirectory(program)
")
file(WRITE "${WORK}/whole/framework/CMakeLists.txt" "add_subdirectory(\"${SDK}\" sdk)\n")
file(WRITE "${WORK}/whole/program/main.cpp" "int main() {}\n")
file(WRITE "${WORK}/whole/program/CMakeLists.txt" "add_executable(program main.cpp)
target_link_libraries(program PRIVATE sonore_sdk)
get_target_property(libraries sonore_sdk INTERFACE_LINK_LIBRARIES)
get_target_property(options sonore_sdk INTERFACE_LINK_OPTIONS)
message(STATUS \"it brings: \${libraries} \${options}\")
")
function(_sdk_brings name expected)
  string(REPLACE "-S;${WORK};" "-S;${WORK}/whole;" whole "${configure}")
  execute_process(COMMAND ${whole} -B "${WORK}/whole/${name}" ${ARGN}
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(NOT rc EQUAL 0 OR NOT out MATCHES "it brings: [^\r\n]*${expected}")
    message(FATAL_ERROR "with ${ARGN}, sonore_sdk does not bring ${expected} (${rc}):\n${out}")
  endif()
endfunction()
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
  _sdk_brings(threads "-l?pthread" -DCMAKE_HAVE_LIBC_PTHREAD=OFF)
endif()
_sdk_brings(android "max-page-size=16384" -DAS_ANDROID=ON)

message(STATUS "an Android app has its page, a Mac's bundles are their vendor's, a setting reaches "
               "every compile of the plugin, and each system gets its own version, loader and libraries${undefinedNote}")
