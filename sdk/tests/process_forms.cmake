# SPDX-License-Identifier: Apache-2.0
# Which forms of process() go together. Two of them declared side by side,
# where only one is ever called, used to build without a word: an instrument
# with a 64-bit form beside its MIDI form was silent in a 64-bit host, and an
# effect with a MIDI form and a sidechain form never got its notes. The plugin
# (clap_wrapper.h) and the preview (wasm_abi.h) each refuse such a pair and
# say what to declare; a set that works still builds.
#
#   cmake -DSDK=<sdk dir> -DWORK=<scratch dir> -DGEN=<generator>
#         [-DPLATFORM=<x64>] [-DTOOLSET=<ClangCL>] -P process_forms.cmake

cmake_minimum_required(VERSION 3.21)
foreach(arg SDK WORK GEN)
  if(NOT DEFINED ${arg})
    message(FATAL_ERROR "process_forms.cmake needs -D${arg}=...")
  endif()
endforeach()
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

file(WRITE "${WORK}/forms.cpp" [==[
#define SONORE_NUM_PARAMS 1
#include <sonore/dsp.h>
using sonore::AudioBlock;
struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
#ifdef HAS_PLAIN
  void process(AudioBlock<float>&, const float*) {}
#endif
#ifdef HAS_MIDI
  void process(AudioBlock<float>&, const float*, sonore::MidiBuffer&) {}
#endif
#ifdef HAS_KEY
  void process(AudioBlock<float>&, AudioBlock<float>&, const float*) {}
#endif
#ifdef HAS_CONTEXT
  void process(sonore::ProcessContext&, const float*) {}
#endif
#ifdef HAS_PLAIN64
  void process(AudioBlock<double>&, const float*) {}
#endif
#ifdef HAS_CONTEXT64
  void process(sonore::ProcessContextT<double>&, const float*) {}
#endif
};
#ifdef HAS_PREVIEW
#include <sonore/wasm_abi.h>
#else
#include <sonore/plugin.h>
static const sonore::ParamInfo kParamTable[] = {{"g", "G", "dB", -24.0f, 24.0f, 0.0f}};
static const sonore::PluginDescriptor kDesc = {"com.example.forms", "Forms", "Me", "1.0.0", "", "", false,
                                               kParamTable, 1};
#include <sonore/formats.h>
#endif
]==])

# Each set of forms is a target. Every one as the preview, a small file; the
# plugin, a large one, for each thing it can say. Built for Debug, the
# quickest: what is asked is settled before any code is made.
set(refused MIDI+KEY MIDI+PLAIN64 CONTEXT+PLAIN64 PREVIEW+MIDI+KEY PREVIEW+MIDI+PLAIN64 PREVIEW+KEY+PLAIN64
    PREVIEW+CONTEXT+PLAIN64)
set(taken MIDI+KEY+CONTEXT+CONTEXT64 PREVIEW+PLAIN+PLAIN64 PREVIEW+MIDI+KEY+CONTEXT PREVIEW+MIDI+CONTEXT64
    PREVIEW+KEY+CONTEXT64 PREVIEW+CONTEXT+CONTEXT64+PLAIN64)
set(targets "")
foreach(forms IN LISTS refused taken)
  string(REPLACE "+" " HAS_" defs "HAS_${forms}")
  string(APPEND targets "forms(${forms} ${defs})\n")
endforeach()
file(WRITE "${WORK}/CMakeLists.txt" "cmake_minimum_required(VERSION 3.21)
project(ProcessForms LANGUAGES CXX)
set(SONORE_GUI OFF)
add_subdirectory(\"${SDK}\" sonore-sdk)
function(forms name)
  add_library(\${name} OBJECT EXCLUDE_FROM_ALL forms.cpp)
  target_link_libraries(\${name} PRIVATE sonore_sdk)
  target_compile_definitions(\${name} PRIVATE \${ARGN})
endfunction()
${targets}")

set(configure "${CMAKE_COMMAND}" -S "${WORK}" -B "${WORK}/build" -G "${GEN}" -DCMAKE_BUILD_TYPE=Debug)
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
foreach(forms IN LISTS refused taken)
  execute_process(COMMAND "${CMAKE_COMMAND}" --build "${WORK}/build" --config Debug --target ${forms}
                  RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(forms IN_LIST taken)
    if(NOT rc EQUAL 0)
      message(FATAL_ERROR "${forms}: these go together and did not build (${rc}):\n${out}")
    endif()
  elseif(rc EQUAL 0)
    message(FATAL_ERROR "${forms}: one of these is never called, and it built without a word")
  elseif(NOT out MATCHES "only one of them would be called|is handed no MIDI")
    message(FATAL_ERROR "${forms}: the build stopped without saying why (${rc}):\n${out}")
  endif()
endforeach()
message(STATUS "a pair of process() forms of which one is never called does not build, and says what does")
