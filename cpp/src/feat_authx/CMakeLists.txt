# astrala_feat_authx (WP-18): single sign-on (OIDC), invitations, registration, TOTP enrolment, API-key management,
# the Llama-app import and the Orrery 2.x data-folder upgrade. Builds on the sign-in package (feat_auth) and its
# shared route helpers (its routes.hpp / pages.hpp / internal.hpp, included from its source folder).
# Windows: SQLite and zlib from the toolchain prefix (CMake's FindSQLite3 / FindZLIB), advapi32 for owner-only DACLs.
set(_ax_libs sqlite3 z)
if(ASTRALA_WINDOWS)
  find_package(SQLite3 REQUIRED)
  find_package(ZLIB REQUIRED)
  set(_ax_libs SQLite::SQLite3 ZLIB::ZLIB advapi32)
endif()
astrala_library(feat_authx
  SOURCES oidc.cpp account_routes.cpp migrate.cpp register.cpp
  DEPS app feat_auth crypto netclient
  LIBS ${_ax_libs})
target_include_directories(astrala_feat_authx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/feat_auth)
# /api/migrate/llama writes through the local-models package's Presets when that package is in the build.
if(ASTRALA_ONLY STREQUAL "" OR "feat_localmodels" IN_LIST ASTRALA_ONLY)
  target_link_libraries(astrala_feat_authx PUBLIC astrala_feat_localmodels)
  target_compile_definitions(astrala_feat_authx PUBLIC ASTRALA_AX_HAVE_LOCALMODELS=1)
else()
  target_compile_definitions(astrala_feat_authx PUBLIC ASTRALA_AX_HAVE_LOCALMODELS=0)
endif()

astrala_test(feat_authx SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/harness.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/rig.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/oidc_unit_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/oidc_flow_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/oidc_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/config_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/migration_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/hostile_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/migrate_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_authx/binary_test.cpp)
target_include_directories(test_feat_authx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/src/feat_auth
                                                   ${CMAKE_SOURCE_DIR}/tests ${CMAKE_SOURCE_DIR}/tests/app)
get_filename_component(_ax_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(_ax_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_authx PRIVATE
  ASTRALA_AX_ROOT="${_ax_root}"
  ASTRALA_AX_SCRATCH="${_ax_root}/.test-data/cpp-wp18/${_ax_build_name}"
  ASTRALA_AX_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_authx/fixtures"
  ASTRALA_AX_FAKE_IDP="${CMAKE_BINARY_DIR}/src/feat_authx/astrala-test-authx-fake-idp")
# The fake identity provider (tests/feat_authx/fake_idp.cpp, replaced fake_idp.py on 2026-12-10) is built on the test
# kit (src/http_suite, configured after this folder): include http_suite in ASTRALA_ONLY.
function(astrala_feat_authx_late)
  if(TARGET astrala_http_suite)
    add_executable(astrala-test-authx-fake-idp ${CMAKE_SOURCE_DIR}/tests/feat_authx/fake_idp.cpp)
    target_link_libraries(astrala-test-authx-fake-idp PRIVATE astrala_http_suite)
    set_target_properties(astrala-test-authx-fake-idp PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/src/feat_authx)
    add_dependencies(test_feat_authx astrala-test-authx-fake-idp)
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_feat_authx_late)

# The core's HTTP test client (tests/app/support.cpp) compiled with the core's private include folder, apart from
# the test sources (whose internal.hpp is the sign-in package's).
add_library(test_feat_authx_support OBJECT ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_authx_support PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_feat_authx_support PRIVATE astrala_app)
target_compile_definitions(test_feat_authx_support PRIVATE
  ASTRALA_APP_ROOT="${_ax_root}"
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${_ax_root}/.test-data/cpp-wp18/${_ax_build_name}/core")
target_link_libraries(test_feat_authx PRIVATE test_feat_authx_support)

# binary_test.cpp drives the real astrala-server when the server is part of this configure.
if(ASTRALA_ONLY STREQUAL "" OR "server" IN_LIST ASTRALA_ONLY)
  target_compile_definitions(test_feat_authx PRIVATE ASTRALA_AX_SERVER_BIN="$<TARGET_FILE:astrala-server>")
  add_dependencies(test_feat_authx astrala-server)
endif()
