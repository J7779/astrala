# astrala_base: JSON, text, encodings, time and ids, TOML, files, logging. Depends on nothing but the system.
# Files: fs_paths.cpp (path confinement) everywhere, fs.cpp (POSIX) on macOS and Linux, fs_windows.cpp on Windows.
if(ASTRALA_WINDOWS)
  set(_base_fs fs_windows.cpp)
  set(_base_libs bcrypt advapi32 ntdll)
else()
  set(_base_fs fs.cpp)
  set(_base_libs)
endif()
astrala_library(base SOURCES json.cpp text.cpp encoding.cpp clock.cpp ids.cpp toml.cpp fs_paths.cpp ${_base_fs} log.cpp ini.cpp
                FRAMEWORKS Security LIBS ${_base_libs})
astrala_test(base SOURCES
  ${CMAKE_SOURCE_DIR}/tests/base/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/json_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/text_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/encoding_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/clock_ids_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/toml_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/fs_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/log_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/log_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/base/ini_test.cpp)

# Golden corpora (tests/base/corpus/): made once on 2026-12-10 by the Python reference (json, tomllib, urllib,
# datetime, astrala/presets.py, astrala redaction; see docs/status/cleanup2.md) and checked in; a missing corpus
# file is a test failure. ASTRALA_BASE_TEST_DATA is the scratch folder of the fs and log tests.
set(ASTRALA_BASE_TEST_DATA "${CMAKE_SOURCE_DIR}/../.test-data/cpp-base")
target_compile_definitions(test_base PRIVATE ASTRALA_BASE_TEST_DATA="${ASTRALA_BASE_TEST_DATA}"
                                             ASTRALA_BASE_CORPUS="${CMAKE_SOURCE_DIR}/tests/base/corpus")
