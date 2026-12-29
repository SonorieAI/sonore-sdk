# SPDX-License-Identifier: Apache-2.0
# An APK with a web page, installed and started on an Android device or
# emulator: the page is a window over the activity, which must outlive what a
# phone does to it. Escape took it away for good, as Back did, and left a black
# app that still played; and the app ended with the page's process.
#
#   cmake -DADB=<adb> -DAPK=<app.apk> -DPACKAGE=<its package> -P android_app.cmake
#
# ANDROID_SERIAL picks the device when several are attached. The page's process
# is ended where the shell may (an emulator without the Play Store).
cmake_minimum_required(VERSION 3.21)

if(NOT ADB)
  message(FATAL_ERROR "android_app.cmake: ADB is not set (no adb was found at configure time)")
endif()

function(shell out)
  execute_process(COMMAND "${ADB}" shell ${ARGN} OUTPUT_VARIABLE _said ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
  string(REPLACE "\r" "" _said "${_said}")
  set(${out} "${_said}" PARENT_SCOPE)
endfunction()
function(pause seconds)
  execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep ${seconds})
endfunction()

# What has the keyboard: the page's window, the activity's own (the page is
# gone), or another app's.
function(front out)
  shell(_focus "dumpsys window | grep mCurrentFocus")
  if(_focus MATCHES "Panel|PopupWindow")
    set(${out} "page" PARENT_SCOPE)
  elseif(_focus MATCHES "${PACKAGE}/")
    set(${out} "activity" PARENT_SCOPE)
  else()
    set(${out} "other" PARENT_SCOPE)
  endif()
endfunction()
function(expect wanted what)
  foreach(_try RANGE 20)
    front(_front)
    if(_front STREQUAL wanted)
      message(STATUS "ok   ${what}")
      return()
    endif()
    pause(1)
  endforeach()
  shell(_focus "dumpsys window | grep mCurrentFocus")
  shell(_ignored "am force-stop ${PACKAGE}")
  message(FATAL_ERROR "FAIL ${what}: in front is ${_front} (${_focus})")
endfunction()

execute_process(COMMAND "${ADB}" install -r -g "${APK}" OUTPUT_QUIET RESULT_VARIABLE _r)
if(NOT _r EQUAL 0)
  message(FATAL_ERROR "android_app.cmake: could not install ${APK}")
endif()
shell(_ignored "input keyevent WAKEUP; wm dismiss-keyguard; am force-stop ${PACKAGE}")
set(_start "am start -W -n ${PACKAGE}/android.app.NativeActivity")
shell(_ignored "${_start}")
expect(page "the app opens with its page")
pause(2)

shell(_ignored "input keyevent ESCAPE")
pause(1)
expect(page "Escape leaves the page there")

shell(_user "su 0 id -u")
if(_user STREQUAL "0")
  shell(_app "pidof ${PACKAGE}")
  shell(_pages "ps -A -o PID,NAME | grep sandboxed_process")
  string(REGEX MATCHALL "(^|\n) *[0-9]+" _pids "${_pages}")
  list(TRANSFORM _pids STRIP)
  list(JOIN _pids " " _pids)
  if(_pids STREQUAL "")
    message(FATAL_ERROR "FAIL the page has a process of its own")
  endif()
  shell(_ignored "su 0 kill -9 ${_pids}")
  pause(2)
  expect(page "its process ended, the page is loaded again")
  shell(_same "pidof ${PACKAGE}")
  if(NOT _same STREQUAL _app)
    message(FATAL_ERROR "FAIL the app goes on: it was process ${_app} and is ${_same}")
  endif()
  message(STATUS "ok   the app goes on")
else()
  message(STATUS "skipped: this shell may not end the page's process")
endif()

shell(_ignored "input keyevent BACK")
expect(other "Back leaves the app")
shell(_ignored "${_start}")
expect(page "opened again, it has its page")
shell(_ignored "am force-stop ${PACKAGE}")
