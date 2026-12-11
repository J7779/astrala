# astrala_feat_helpers (WP-25): HelperHost over proc::Helper (no model helpers: MLX was removed 2026-12-10) and the
# app update check (features "helpers" order 5 and "appupdate" order 126).
astrala_library(feat_helpers
  SOURCES host.cpp appupdate.cpp register.cpp
  DEPS app crypto netclient platform)
target_include_directories(astrala_feat_helpers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_helpers PROPERTIES ASTRALA_FEATURE_SET ON)

astrala_test(feat_helpers SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_helpers/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_helpers/host_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_helpers/appupdate_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_helpers/appupdate_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_helpers/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_helpers PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                     ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
get_filename_component(_wp25_build ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_helpers PRIVATE
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp25/${_wp25_build}"
  ASTRALA_WP25_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp25/${_wp25_build}")
# C++ helper programs (src/helperkit, src/jinja, src/cdp) through the host: the JavaScript custom_tool with the core's
# http answer, the interpreter program next to it.
target_sources(test_feat_helpers PRIVATE ${CMAKE_SOURCE_DIR}/tests/feat_helpers/customtool_test.cpp)
target_link_libraries(test_feat_helpers PRIVATE astrala_helperkit_net)
if(ASTRALA_MACOS)
  add_dependencies(test_feat_helpers custom_tool interpreter)
  target_compile_definitions(test_feat_helpers PRIVATE ASTRALA_HAVE_JS=1)
else()
  target_compile_definitions(test_feat_helpers PRIVATE ASTRALA_HAVE_JS=0)   # no JavaScriptCore: see src/helperkit
endif()
target_compile_definitions(test_feat_helpers PRIVATE ASTRALA_BUILD_HELPERS_DIR="${CMAKE_BINARY_DIR}/helpers")
# The appupdate tests sign feeds and serve a fake update feed with the test kit (src/http_suite, configured after this
# folder): Ed25519Key and FakeFeed replaced fixtures/sign_feeds.py and fixtures/feed_server.py on 2026-12-10.
function(astrala_feat_helpers_late)
  if(TARGET astrala_http_suite)
    target_link_libraries(test_feat_helpers PRIVATE astrala_http_suite)
  endif()
endfunction()
cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL astrala_feat_helpers_late)
