# SPDX-License-Identifier: Apache-2.0
# What the helpers put on the targets of a system this computer is not: the
# project below only configures, told that it is Android or a Mac, and reads
# its targets' properties back.
#
#   * An Android app is two targets, and the page of UI_DIR went on the shell
#     program alone: the APK opened without it.
#   * A Mac's CLAP and VST3 were com.sonorie.<target>, with no version, whatever
#     the project gave.
#
#   cmake -DSDK=<sdk dir> -DWORK=<scratch dir> -DGEN=<generator>
#         [-DPLATFORM=<x64>] [-DTOOLSET=<ClangCL>] -P helper_targets.cmake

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
message(STATUS "an Android app has its page, and a Mac's bundles are their vendor's")
