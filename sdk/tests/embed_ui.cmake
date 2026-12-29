# SPDX-License-Identifier: Apache-2.0
# sonore_add_ui() on a folder as people have them: files and folders with
# brackets, quotes, spaces, an & and other alphabets in their names, an empty
# file, and one of a megabyte. A program built with it compares its table with
# the folder, both ways and byte for byte.
#
# Then the builds after the first: a file edited, a file added, one added that
# is older than the build, one taken away, and nothing changed at all, which
# must not embed again.
#
#   cmake -DSDK=<sdk dir> -DWORK=<scratch dir> -DCONFIG=<Release> -DGEN=<generator>
#         [-DPLATFORM=<x64>] [-DTOOLSET=<ClangCL>] -P embed_ui.cmake

foreach(arg SDK WORK CONFIG GEN)
  if(NOT DEFINED ${arg})
    message(FATAL_ERROR "embed_ui.cmake needs -D${arg}=...")
  endif()
endforeach()
file(REMOVE_RECURSE "${WORK}")
set(project "${WORK}/page (R&D) [v2]")
set(ui "${project}/ui [new]")
file(MAKE_DIRECTORY "${ui}")

file(WRITE "${ui}/index.html" "<!doctype html><p>\"quoted\" \\ $x ; [</p>")
file(WRITE "${ui}/js/app.js" "// ]] a\n")
file(WRITE "${ui}/img[1].png" "one")
file(WRITE "${ui}/img].png" "two")
file(WRITE "${ui}/[x/a.js" "three")
file(WRITE "${ui}/it's & #1 (2) é.js" "four")
# (Not "a%20b", which MSBuild looks for as "a b": embedded right, every time.)
file(WRITE "${ui}/$x @z@ 100% b.txt" "five")
file(WRITE "${ui}/Ñandú/ñ.txt" "six")
file(WRITE "${ui}/empty.bin" "")
file(WRITE "${ui}/.DS_Store" "stays out")
string(RANDOM LENGTH 1021 RANDOM_SEED 1 some)
string(REPEAT "${some}" 1027 much)
file(WRITE "${ui}/model.glb" "${much}")

file(WRITE "${project}/main.cpp" [==[
#include SONORE_UI_ASSETS_HEADER
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
namespace fs = std::filesystem;
int main() {
  const auto& ui = kSonoreUiAssets;
  const fs::path root = fs::u8path(UI);
  size_t onDisk = 0, bad = 0;
  for (const auto& e : fs::recursive_directory_iterator(root))
    onDisk += e.is_regular_file() && e.path().filename() != ".DS_Store";
  for (size_t i = 0; i < ui.count; ++i) {
    std::ifstream in(root / fs::u8path(ui.items[i].path), std::ios::binary);
    const std::string file((std::istreambuf_iterator<char>(in)), {});
    if (in.is_open() && file == std::string((const char*) ui.items[i].data, ui.items[i].size)) continue;
    std::printf("FAIL %s is not the file in the folder\n", ui.items[i].path);
    ++bad;
  }
  std::printf("%d files compared, %d in the folder, %d wrong\n", (int) ui.count, (int) onDisk, (int) bad);
  return bad || ui.count != onDisk || !ui.entryAsset();
}
]==])
file(WRITE "${project}/CMakeLists.txt" "cmake_minimum_required(VERSION 3.21)
project(EmbedUi LANGUAGES CXX)
set(SONORE_GUI OFF)
add_subdirectory(\"${SDK}\" sonore-sdk)
add_executable(embed main.cpp)
target_link_libraries(embed PRIVATE sonore_sdk)
target_compile_definitions(embed PRIVATE [==[UI=\"${ui}\"]==])
sonore_add_ui(embed DIR [==[ui [new]]==] ENTRY index.html)
add_custom_target(compare COMMAND embed VERBATIM)
# A step like it that is none of the SDK's, to know the build tool by.
add_custom_command(OUTPUT control.txt COMMAND \"\${CMAKE_COMMAND}\" -E touch control.txt
                   DEPENDS \"${SDK}/cmake/SonoreEmbedUi.cmake\" main.cpp VERBATIM)
target_sources(embed PRIVATE control.txt)
file(WRITE \"\${CMAKE_BINARY_DIR}/msvc.txt\" \"\${MSVC}\")
add_dependencies(compare embed)
")

set(configure "${CMAKE_COMMAND}" -S "${project}" -B "${project}/build" -G "${GEN}" "-DCMAKE_BUILD_TYPE=${CONFIG}")
if(PLATFORM)
  list(APPEND configure -A "${PLATFORM}")
endif()
if(TOOLSET)
  list(APPEND configure -T "${TOOLSET}")
endif()
execute_process(COMMAND ${configure} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "configuring failed (${rc}):\n${out}")
endif()
function(_compare when expected)
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${project}/build" --config "${CONFIG}" --target compare
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(NOT rc EQUAL 0 OR NOT out MATCHES "${expected} files compared, ${expected} in the folder, 0 wrong")
    message(FATAL_ERROR "${when}: the program does not have the folder (${rc}):\n${out}")
  endif()
endfunction()
set(header "${project}/build/sonore_ui/embed/sonore_ui_assets.h")

# The make a Mac has tells the time in whole seconds: an edit in the second of
# the build is no edit to it, which a person does not manage and this did.
function(_later)
  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1)
  endif()
endfunction()
_compare("the first build" 10)
# cl.exe takes 10 GB of memory for 8 MB of string, and none over 20 MB or so.
file(READ "${project}/build/msvc.txt" msvc)
file(STRINGS "${header}" strings REGEX "^static const char d[0-9]+" LIMIT_COUNT 1)
if(msvc AND strings)
  message(FATAL_ERROR "the folder is in strings, which Visual Studio cannot compile at any size")
endif()
_later()
file(APPEND "${ui}/img].png" " edited")
_compare("a file edited" 10)
_later()
file(WRITE "${ui}/added [2].css" "p{}")
_compare("a file added" 11)
_later()
# As a copy out of a zip has: this file's date, which is before the build's.
file(COPY "${CMAKE_CURRENT_LIST_FILE}" DESTINATION "${ui}")
_compare("a file older than the build added" 12)
_later()
file(REMOVE "${ui}/img[1].png")
_compare("a file taken away" 11)
_later()
file(APPEND "${ui}/$x @z@ 100% b.txt" " edited")
_compare("a file with a % in its name edited" 11)
# MSBuild does not track files under AppData or TEMP, and runs every step there
# each time: then so did the control, and there is nothing to see.
set(control "${project}/build/control.txt")
file(TIMESTAMP "${header}" before "%s")
file(TIMESTAMP "${control}" controlBefore "%s")
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1)
_compare("nothing changed" 11)
file(TIMESTAMP "${header}" after "%s")
file(TIMESTAMP "${control}" controlAfter "%s")
if(before STREQUAL "" OR controlBefore STREQUAL "")
  message(FATAL_ERROR "the build did not write ${header} and ${control}")
elseif(NOT controlBefore STREQUAL controlAfter)
  message(STATUS "(this build tool runs every step each time here; not checked that ours is not)")
elseif(NOT before STREQUAL after)
  message(FATAL_ERROR "a build with nothing changed embedded the folder again")
endif()
message(STATUS "a folder with every kind of name is the plugin's, byte for byte, and follows its files")
