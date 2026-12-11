# Build and packaging tools without Python (NP-07 "buildtools"). One folder per program; shared code in the library
# astrala_buildtools (common/). Configure with at least
#   -DASTRALA_ONLY="base;crypto;proc;license;textlib;buildtools"
# and add "http;db;netclient;tls;app;server;feat_providers;feat_helpers" (with their dependencies) for
# astrala-sign-update-feed (it checks a feed with the app's own update code) and for the tests that run astrala-server.
# Libraries are configured in alphabetical order, so the optional parts are decided from ASTRALA_ONLY, not TARGET.
set(ASTRALA_BT_REPO "${CMAKE_SOURCE_DIR}/..")
get_filename_component(_bt_build ${CMAKE_BINARY_DIR} NAME)
set(ASTRALA_BT_SCRATCH "${CMAKE_SOURCE_DIR}/../.test-data/np07/${_bt_build}")

function(_bt_configured lib out)
  if(EXISTS ${CMAKE_SOURCE_DIR}/src/${lib}/CMakeLists.txt AND (ASTRALA_ONLY STREQUAL "" OR lib IN_LIST ASTRALA_ONLY))
    set(${out} 1 PARENT_SCOPE)
  else()
    set(${out} 0 PARENT_SCOPE)
  endif()
endfunction()
_bt_configured(feat_helpers _bt_have_feed)
_bt_configured(server _bt_have_server)

# macOS: Security.framework keys and CoreFoundation plists. Elsewhere: keys through the crypto library (OpenSSL) and
# the portable XML plist reader/writer (common/plist_portable.cpp).
set(_bt_platform_sources "")
if(NOT ASTRALA_MACOS)
  set(_bt_platform_sources common/plist_portable.cpp)
endif()
astrala_library(buildtools
  SOURCES common/ed25519_sign.cpp common/macho.cpp common/bundle_check.cpp common/run.cpp common/keyfile.cpp
          common/plist.cpp common/text_tools.cpp pack/pack.cpp ${_bt_platform_sources}
  DEPS base crypto proc license textlib
  FRAMEWORKS Security CoreFoundation
  LIBS $<$<BOOL:${ASTRALA_WINDOWS}>:advapi32>)   # Windows: owner-only DACL of key files
target_include_directories(astrala_buildtools PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/common ${CMAKE_CURRENT_SOURCE_DIR}/pack)

function(astrala_buildtool name)
  cmake_parse_arguments(T "" "" "SOURCES;DEPS" ${ARGN})
  add_executable(${name} ${T_SOURCES})
  target_link_libraries(${name} PRIVATE astrala_buildtools)
  foreach(d IN LISTS T_DEPS)
    target_link_libraries(${name} PRIVATE astrala_${d})
  endforeach()
  target_compile_definitions(${name} PRIVATE ASTRALA_REPO_ROOT="${ASTRALA_BT_REPO}")
endfunction()

if(ASTRALA_WINDOWS)
  astrala_buildtool(astrala-gpu-lock SOURCES gpu_lock/main_windows.cpp)   # LockFileEx, CreateProcessW, job object
  target_link_libraries(astrala-gpu-lock PRIVATE shell32)
else()
  astrala_buildtool(astrala-gpu-lock SOURCES gpu_lock/main.cpp)
endif()
astrala_buildtool(astrala-dev-license SOURCES dev_license/main.cpp)
astrala_buildtool(astrala-route-table SOURCES route_table/main.cpp)
astrala_buildtool(astrala-shell-template SOURCES shell_template/main.cpp)
astrala_buildtool(astrala-pack SOURCES pack/main.cpp)
set(_bt_targets astrala-gpu-lock astrala-dev-license astrala-route-table astrala-shell-template astrala-pack)
set(_bt_server "")
if(_bt_have_server)
  set(_bt_server "$<TARGET_FILE:astrala-server>")
  target_compile_definitions(astrala-route-table PRIVATE ASTRALA_DEFAULT_SERVER="${_bt_server}")
endif()
if(_bt_have_feed)
  astrala_buildtool(astrala-sign-update-feed SOURCES sign_update_feed/main.cpp DEPS feat_helpers)
  if(ASTRALA_MACOS)
    target_link_options(astrala-sign-update-feed PRIVATE "LINKER:-no_warn_duplicate_libraries")
  endif()
  list(APPEND _bt_targets astrala-sign-update-feed)
else()
  message(STATUS "buildtools: astrala-sign-update-feed needs feat_helpers in ASTRALA_ONLY; not built")
endif()

set(_bt_tests main gpu_lock_test generated_data_test ed25519_sign_test macho_test dev_license_test text_tools_test pack_test)
if(_bt_have_feed)
  list(APPEND _bt_tests feed_tool_test)
endif()
set(_bt_sources "")
foreach(t IN LISTS _bt_tests)
  list(APPEND _bt_sources ${CMAKE_SOURCE_DIR}/tests/buildtools/${t}.cpp)
endforeach()
astrala_test(buildtools SOURCES ${_bt_sources})
add_dependencies(test_buildtools ${_bt_targets})
# The generated-data test compares tables with ICU: the system icucore on macOS, astrala::icu elsewhere.
if(ASTRALA_MACOS)
  target_link_libraries(test_buildtools PRIVATE icucore)
else()
  target_link_libraries(test_buildtools PRIVATE astrala::icu)
endif()
if(_bt_have_server)
  add_dependencies(test_buildtools astrala-server)
endif()
if(_bt_have_feed)
  target_link_libraries(test_buildtools PRIVATE astrala_feat_helpers)
  if(ASTRALA_MACOS)
    target_link_options(test_buildtools PRIVATE "LINKER:-no_warn_duplicate_libraries")
  endif()
endif()
target_compile_definitions(test_buildtools PRIVATE
  ASTRALA_REPO_ROOT="${ASTRALA_BT_REPO}"
  ASTRALA_TOOLS_SCRATCH="${ASTRALA_BT_SCRATCH}"
  ASTRALA_TOOLS_BIN="${CMAKE_CURRENT_BINARY_DIR}"
  ASTRALA_TOOLS_HAVE_FEED=${_bt_have_feed}
  ASTRALA_TOOLS_SERVER="${_bt_server}")
set_tests_properties(buildtools PROPERTIES TIMEOUT 1800)
