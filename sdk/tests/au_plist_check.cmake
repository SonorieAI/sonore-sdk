# SPDX-License-Identifier: Apache-2.0
# The Audio Unit's Info.plist is XML, configured from a template by
# sonore_add_au -- and a plist that does not parse is a component that is
# never registered, with nothing said. Configured here with names a user may
# well have, and checked as a strict parser would read it:
#   * every '&' in it starts an entity: "Smith & Sons" went in as it was;
#   * no comment holds a double hyphen, which XML forbids there: the
#     template's own comment had one.
# Run as: cmake -DSDK=<sdk dir> -DOUT=<file to write> -P au_plist_check.cmake

include("${SDK}/cmake/SonoreSDKHelpers.cmake")

_sonore_xml_escape(SONORE_AU_NAME "Plug")
_sonore_xml_escape(SONORE_AU_SUBTYPE "S&<1")
_sonore_xml_escape(SONORE_AU_MANUFACTURER "Smth")
_sonore_xml_escape(SONORE_AU_TYPE "aufx")
_sonore_xml_escape(SONORE_AU_VENDOR "Smith & Sons <Audio>")
_sonore_xml_escape(SONORE_AU_DISPLAY_NAME "Tone & Tube")
_sonore_xml_escape(SONORE_AU_BUNDLE_ID "com.smith.tone")
set(SONORE_AU_VERSION "1.0.0")
set(SONORE_AU_VERSION_INT 65536)
configure_file("${SDK}/cmake/AudioUnit-Info.plist.in" "${OUT}" @ONLY)
file(READ "${OUT}" xml)

# The entities removed, no '&' may be left. (Not a regex over the matches: a
# CMake list splits each "&amp;" at its semicolon.)
string(REPLACE "&amp;" "" unescaped "${xml}")
string(REPLACE "&lt;" "" unescaped "${unescaped}")
string(REPLACE "&gt;" "" unescaped "${unescaped}")
string(FIND "${unescaped}" "&" rawAmpersand)
if(NOT rawAmpersand EQUAL -1)
  message(FATAL_ERROR "a raw '&' in the Audio Unit plist")
endif()

string(REPLACE "<!--" "" bare "${xml}")
string(REPLACE "-->" "" bare "${bare}")
string(FIND "${bare}" "--" doubleHyphen)
if(NOT doubleHyphen EQUAL -1)
  message(FATAL_ERROR "a double hyphen inside a comment of the Audio Unit plist")
endif()

string(FIND "${xml}" "<string>Smith &amp; Sons &lt;Audio&gt;: Tone &amp; Tube</string>" named)
if(named EQUAL -1)
  message(FATAL_ERROR "the vendor and name did not arrive escaped in the Audio Unit plist")
endif()
message(STATUS "the Audio Unit plist is well-formed XML with any vendor and name")

# The version numbers a system compares: a later version is never a smaller
# one, whatever its parts are. (The warning for 300 is meant to be there.)
foreach(rule _sonore_au_version_int _sonore_android_version_code)
  set(before 0)
  foreach(version 0.9.9 1.0.0 1.0.1 1.0.99 1.0.300 1.1.0 1.1.200 1.99.0 1.250.7 2.0.0 10.0.0)
    cmake_language(CALL ${rule} number "${version}")
    if(NOT number GREATER before)
      message(FATAL_ERROR "${rule}: ${version} is ${number}, not above the ${before} before it")
    endif()
    set(before ${number})
  endforeach()
endforeach()

# A bundle id as an Android package: one that is a package already is left
# alone, for the apps installed under it, and any other is made into one.
# aapt2 takes these and refused the ones they come from.
foreach(pair "com.sonorie.saturator=com.sonorie.saturator" "com.My_Co.p8Bit=com.My_Co.p8Bit"
             "com.8dio.p8bit=com.p8dio.p8bit" "com.112db.80.x=com.p112db.p80.x"
             "com.my-company._x=com.my_company.p_x" "8.a=p8.a")
  string(REPLACE "=" ";" pair "${pair}")
  list(GET pair 0 id)
  list(GET pair 1 wanted)
  _sonore_android_package(package "${id}")
  if(NOT package STREQUAL wanted)
    message(FATAL_ERROR "the Android package for ${id} is ${package}, not ${wanted}")
  endif()
endforeach()
_sonore_au_version_int(number 1.2.3)
if(NOT number EQUAL 66051)
  message(FATAL_ERROR "1.2.3 is 0x010203 to an Audio Unit host, not ${number}")
endif()
