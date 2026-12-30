# Astrala C++ core. C++26 with Clang and libc++. On macOS it uses the system frameworks only; on Linux (and Windows) the
# same services come from well-known open-source libraries (OpenSSL, ICU, libcurl, libxml2, SQLite, zlib, libarchive):
# see cmake/Platform.cmake.
#
#   cmake -S cpp -B cpp/build-<name> [-DCMAKE_BUILD_TYPE=Release] [-DASTRALA_SANITIZE=ON | -DASTRALA_SANITIZE_THREAD=ON] [-DASTRALA_ONLY="base;db"]
#   cmake --build cpp/build-<name> --target test_<lib> -j4 && ctest --test-dir cpp/build-<name> --output-on-failure
#
# Every folder cpp/src/<lib>/ with a CMakeLists.txt is one library `astrala_<lib>`; its tests live in cpp/tests/<lib>/.
# ASTRALA_ONLY limits the configure to the named libraries (list their dependencies too), so one library that does
# not configure yet cannot block the others.
cmake_minimum_required(VERSION 3.28)
project(astrala VERSION 4.0.0 LANGUAGES C CXX)
if(APPLE)
  enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)   # no C++ modules here: Ninja would scan every source file for them first
if(APPLE)
  set(CMAKE_OBJCXX_STANDARD 26)
  set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
  set(CMAKE_OSX_ARCHITECTURES arm64)
  set(CMAKE_OSX_DEPLOYMENT_TARGET 27.0)
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(ASTRALA_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer (test builds)" OFF)
option(ASTRALA_SANITIZE_THREAD "Build with ThreadSanitizer (test builds; not together with ASTRALA_SANITIZE)" OFF)
set(ASTRALA_ONLY "" CACHE STRING "Configure only these libraries (semicolon separated); empty = all")

include(cmake/Platform.cmake)
include(cmake/Hardening.cmake)
# Feature libraries that depend on each other in a cycle are listed more than once on link lines (CMake repeats them so
# every symbol resolves); Apple ld warns about each repeat. Not a hardening flag: it only silences that note.
if(APPLE)
  add_link_options("LINKER:-no_warn_duplicate_libraries")
endif()
enable_testing()

file(GLOB _libs RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/*)
list(SORT _libs)
foreach(_lib IN LISTS _libs)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/${_lib}/CMakeLists.txt)
    if(ASTRALA_ONLY STREQUAL "" OR _lib IN_LIST ASTRALA_ONLY)
      add_subdirectory(src/${_lib})
    endif()
  endif()
endforeach()

# Browser-driven ports of tests/ui (cpp/tests/ui_suite/CMakeLists.txt decides whether it can build).
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_suite/CMakeLists.txt)
  add_subdirectory(tests/ui_suite)
endif()
