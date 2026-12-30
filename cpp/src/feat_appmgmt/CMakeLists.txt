# astrala_feat_appmgmt (WP-23): engines and open source (component list, pinned llama.cpp runtime install with a
# SHA-256 check and a strict archive reader), app extras (preferences, palette, app lock, launcher, service worker)
# and the licence gate. Three features from one folder: engines (107), appx (119), license (127).
astrala_library(feat_appmgmt
  SOURCES archive.cpp versions.cpp license_feature.cpp appx.cpp engines.cpp engines_routes.cpp register.cpp
  DEPS app license netclient docs crypto proc
  LIBS z)
set_target_properties(astrala_feat_appmgmt PROPERTIES ASTRALA_FEATURE_SET ON)
target_include_directories(astrala_feat_appmgmt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

astrala_test(feat_appmgmt SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/helpers.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/archive_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/versions_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/license_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/appx_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/appx_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/engines_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/engines_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_appmgmt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                     ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
get_filename_component(_am_root "${CMAKE_SOURCE_DIR}/.." ABSOLUTE)
get_filename_component(_am_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_appmgmt PRIVATE
  ASTRALA_AM_FAKE_LLAMA="$<TARGET_FILE:astrala-test-fake-llama>"   # tests/feat_localmodels/fake_llama.cpp
  ASTRALA_APP_ROOT="${_am_root}"
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${_am_root}/.test-data/cpp-wp23/${_am_build_name}"
  ASTRALA_APPMGMT_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_appmgmt/fixtures")
add_dependencies(test_feat_appmgmt astrala-test-fake-llama)
