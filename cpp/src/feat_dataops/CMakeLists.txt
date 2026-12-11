# astrala_feat_dataops (WP-20): backup and restore (encrypted archives), per-user export and delete, secret
# redaction. Python: astrala/dataops.py, astrala/features/dataops.py, astrala/redact.py.
# osfile_posix.cpp / osfile_windows.cpp: the few file-system calls that differ (osfile.hpp).
if(ASTRALA_WINDOWS)
  set(_dataops_os osfile_windows.cpp)
else()
  set(_dataops_os osfile_posix.cpp)
endif()
astrala_library(feat_dataops
  SOURCES redact.cpp pyutil.cpp zipscan.cpp secrets.cpp backup.cpp restore.cpp userdata.cpp routes.cpp register.cpp ${_dataops_os}
  DEPS app crypto docs db textlib
  LIBS astrala::icu
  FRAMEWORKS CoreFoundation)
target_include_directories(astrala_feat_dataops PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

astrala_test(feat_dataops SOURCES
  ${CMAKE_SOURCE_DIR}/tests/feat_dataops/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_dataops/redact_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_dataops/archive_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_dataops/routes_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_dataops/streaming_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/feat_dataops/dataops_ported_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_dataops PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                     ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
get_filename_component(_dataops_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_dataops PRIVATE
  ASTRALA_DATAOPS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_dataops/fixtures"
  ASTRALA_DATAOPS_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp20/${_dataops_build_name}"
  ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp20/${_dataops_build_name}")

# "Delete my data" with the chats and audio packages (media_delete_test.cpp) when both are in the build.
target_sources(test_feat_dataops PRIVATE ${CMAKE_SOURCE_DIR}/tests/feat_dataops/media_delete_test.cpp)
if(TARGET astrala_feat_chats AND TARGET astrala_feat_audio3d)
  target_link_libraries(test_feat_dataops PRIVATE astrala_feat_chats astrala_feat_audio3d)
  target_compile_definitions(test_feat_dataops PRIVATE ASTRALA_DATAOPS_WITH_MEDIA=1)
endif()
if(ASTRALA_WINDOWS)
  target_link_libraries(test_feat_dataops PRIVATE ws2_32)   # the upload tests' loopback client (tests/feat_knowledge/sock.hpp)
endif()
