# SPDX-License-Identifier: Apache-2.0
# An APK with a web page, installed and started on an Android device or
# emulator: the page is a window over the activity, which must outlive what a
# phone does to it. Escape took it away for good, as Back did, and left a black
# app that still played; and the app ended with the page's process.
#
#   cmake -DADB=<adb> -DAPK=<app.apk> -DPACKAGE=<its package> -P android_app.cmake
#
# With tests/data/android_page as the app's UI_DIR it is also typed in, a word in
# it is selected, and it asks something. The screen goes off and on once, which
# went wrong only without a lock screen: `adb shell locksettings set-disabled true`.
#
# ANDROID_SERIAL picks the device when several are attached. The page's process
# is ended where the shell may (an emulator without the Play Store).
cmake_minimum_required(VERSION 3.21)

if(NOT ADB)
  message(FATAL_ERROR "android_app.cmake: ADB is not set (no adb was found at configure time)")
endif()

# One command, or several joined by &&: CMake takes a semicolon for its own.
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

# Where on the page `text` is, as "x y" for a tap on it, or nothing. A page tells
# what is on it only after it was asked once.
function(find_text out text)
  set(${out} "" PARENT_SCOPE)
  foreach(_try RANGE 3)
    shell(_ignored "uiautomator dump /data/local/tmp/sonore_ui.xml")
    shell(_screen "cat /data/local/tmp/sonore_ui.xml && rm /data/local/tmp/sonore_ui.xml")
    if(_screen MATCHES " text=\"${text}\"[^>]* bounds=\"\\[([0-9]+),([0-9]+)\\]\\[([0-9]+),([0-9]+)\\]")
      math(EXPR _x "(${CMAKE_MATCH_1} + ${CMAKE_MATCH_3}) / 2")
      math(EXPR _y "(${CMAKE_MATCH_2} + ${CMAKE_MATCH_4}) / 2")
      set(${out} "${_x} ${_y}" PARENT_SCOPE)
      return()
    endif()
    pause(1)
  endforeach()
endfunction()
function(must what)
  if(NOT (${ARGN}))
    shell(_ignored "am force-stop ${PACKAGE}")
    message(FATAL_ERROR "FAIL ${what}")
  endif()
  message(STATUS "ok   ${what}")
endfunction()

execute_process(COMMAND "${ADB}" install -r -g "${APK}" OUTPUT_QUIET RESULT_VARIABLE _r)
if(NOT _r EQUAL 0)
  message(FATAL_ERROR "android_app.cmake: could not install ${APK}")
endif()
shell(_ignored "input keyevent WAKEUP && sleep 1 && wm dismiss-keyguard && am force-stop ${PACKAGE}")
set(_start "am start -W -n ${PACKAGE}/android.app.NativeActivity")
shell(_ignored "${_start}")
expect(page "the app opens with its page")
pause(2)

shell(_ignored "input keyevent ESCAPE")
pause(1)
expect(page "Escape leaves the page there")

shell(_unlocked "locksettings get-disabled") # a PIN would have it wait for somebody
if(_unlocked STREQUAL "true")
  shell(_ignored "input keyevent SLEEP")
  pause(1)
  shell(_ignored "input keyevent WAKEUP && sleep 1 && wm dismiss-keyguard")
  pause(1)
  expect(page "the screen off and on again, the page has the keyboard")
else()
  message(STATUS "skipped: this device has a lock screen")
endif()

find_text(_word "wonderful")
if(_word)
  string(REGEX REPLACE " .*" "" _x "${_word}")
  string(REGEX REPLACE ".* " "" _y "${_word}")
  math(EXPR _x "${_x} - 150") # the word is at the field's left
  shell(_ignored "input tap ${_x} ${_y}")
  pause(2)
  shell(_keyboard "dumpsys input_method | grep -o mInputShown=true")
  must("a text field has the soft keyboard" _keyboard)
  shell(_ignored "input swipe ${_x} ${_y} ${_x} ${_y} 1300")
  pause(2)
  shell(_toolbar "dumpsys window windows | grep PopupWindow")
  must("a word held is selected, with Cut and Copy beside it" _toolbar)
  shell(_ignored "input keyevent BACK")
  pause(1)
  expect(page "Back closes the keyboard, and not the app")

  find_text(_button "Load again")
  shell(_ignored "input tap ${_button}")
  pause(1)
  find_text(_yes "OK")
  must("a page with a beforeunload handler asks before it loads again" _yes)
  shell(_ignored "input tap ${_yes}")
  pause(2)

  find_text(_button "Delete")
  shell(_ignored "input tap ${_button}")
  pause(1)
  find_text(_yes "OK")
  must("confirm() in the page asks" _yes)
  shell(_ignored "input tap ${_yes}")
  pause(1)
  find_text(_done "It is deleted")
  must("and gives it the answer" _done)
  expect(page "after which the page has the keyboard")
  shell(_ignored "input tap ${_done}") # it asks again, and the page goes below
  pause(1)
  find_text(_yes "OK")
  must("it can ask again" _yes)
else()
  message(STATUS "skipped: this page is not tests/data/android_page")
endif()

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
  expect(page "its process ended, the page is loaded again, and what it asked is gone")
  shell(_same "pidof ${PACKAGE}")
  if(NOT _same STREQUAL _app)
    message(FATAL_ERROR "FAIL the app goes on: it was process ${_app} and is ${_same}")
  endif()
  message(STATUS "ok   the app goes on")
else()
  message(STATUS "skipped: this shell may not end the page's process")
  if(_word)
    shell(_ignored "input keyevent BACK") # what it asks
    pause(1)
  endif()
endif()

shell(_ignored "input keyevent BACK")
expect(other "Back leaves the app")
shell(_ignored "${_start}")
expect(page "opened again, it has its page")
shell(_ignored "am force-stop ${PACKAGE}")
