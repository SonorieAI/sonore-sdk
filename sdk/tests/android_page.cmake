# SPDX-License-Identifier: Apache-2.0
# Whether the library an APK carries holds the page of its UI_DIR
# (tests/data/ui_folder). Without it the app opened the generic editor.
#
#   cmake -DLIB=<lib<target>.so> -P android_page.cmake

file(READ "${CMAKE_CURRENT_LIST_DIR}/data/ui_folder/index.html" page HEX LIMIT 200)
file(READ "${LIB}" library HEX)
string(FIND "${library}" "${page}" at)
if(at EQUAL -1)
  message(FATAL_ERROR "the page of UI_DIR is not in ${LIB}, which is what the APK opens")
endif()
message(STATUS "the page of UI_DIR is in the library the APK carries")
