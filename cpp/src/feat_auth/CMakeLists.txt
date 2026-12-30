# astrala_feat_auth: accounts, sessions, passwords, TOTP check, rate limiter, sign-in routes (WP-02).
# Builds against the app contract headers only: no symbol of astrala_app is needed (roles, the local owner and the
# reply types are header-only or re-implemented privately), so the library and its tests build without WP-01.
# Pages: resources/templates through textlib (WP-03).
# Unicode lower case and character classes: CoreFoundation on macOS, ICU elsewhere.
set(_auth_libs "")
if(NOT ASTRALA_MACOS)
  set(_auth_libs astrala::icu)
endif()
astrala_library(feat_auth
  SOURCES util.cpp ratelimit.cpp users.cpp service.cpp pages.cpp routes.cpp register.cpp
  DEPS base crypto db http textlib
  FRAMEWORKS CoreFoundation
  LIBS ${_auth_libs})
target_include_directories(astrala_feat_auth PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

set(_auth_tests
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/units_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/users_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/routes_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/apikeys_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/hostile_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/concurrency_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_auth/seat_test.cpp)   # WP-01 seat hook
astrala_test(feat_auth SOURCES ${_auth_tests})
target_include_directories(test_feat_auth PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests)
get_filename_component(_auth_repo_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
target_compile_definitions(test_feat_auth PRIVATE ASTRALA_REPO_ROOT="${_auth_repo_root}")

# C++ <-> Python data-folder check against Python-made goldens (tests/feat_auth/fixtures; no Python run).
add_executable(auth_crosscheck ${CMAKE_SOURCE_DIR}/tests/feat_auth/crosscheck_tool.cpp)
target_link_libraries(auth_crosscheck PRIVATE astrala_feat_auth)
target_include_directories(auth_crosscheck PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests)
get_filename_component(_auth_build_name ${CMAKE_BINARY_DIR} NAME)
if(NOT ASTRALA_WINDOWS)   # a zsh script over /usr/bin/sqlite3 and gunzip; the data format it checks is the same on every system
  add_test(NAME feat_auth_python_crosscheck
    COMMAND /bin/zsh ${CMAKE_SOURCE_DIR}/tests/feat_auth/crosscheck.zsh $<TARGET_FILE:auth_crosscheck>
            ${CMAKE_SOURCE_DIR}/../.test-data/cpp-auth/${_auth_build_name})
  set_tests_properties(feat_auth_python_crosscheck PROPERTIES DEPENDS feat_auth)
endif()
