# astrala_feat_publish (WP-09): published agents (versions, web keys, the public API, the hosted page, the widget,
# icons) and the LAN listener. Two features from one library: publish (50) and lanserve (109).
file(GLOB _pub_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
astrala_library(feat_publish
  SOURCES ${_pub_sources}
  DEPS app media proc crypto textlib db http
  LIBS $<$<BOOL:${ASTRALA_WINDOWS}>:ws2_32> $<$<BOOL:${ASTRALA_WINDOWS}>:iphlpapi>)   # Windows: LAN probe bind, adapter list
target_include_directories(astrala_feat_publish PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_publish PROPERTIES ASTRALA_FEATURE_SET ON)
# Optional neighbour: the agent loop runs published turns when it is in the build.
target_compile_definitions(astrala_feat_publish PRIVATE $<$<TARGET_EXISTS:astrala_feat_agent>:ASTRALA_HAVE_AGENT=1>)
target_link_libraries(astrala_feat_publish PRIVATE $<TARGET_NAME_IF_EXISTS:astrala_feat_agent>)

file(GLOB _pub_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_publish/*.cpp)
if(_pub_tests)
  astrala_test(feat_publish SOURCES ${_pub_tests} ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
  target_include_directories(test_feat_publish PRIVATE ${CMAKE_SOURCE_DIR}/src/app ${CMAKE_SOURCE_DIR}/tests
                                                       ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_CURRENT_SOURCE_DIR})
  get_filename_component(_pub_build_name ${CMAKE_BINARY_DIR} NAME)
  target_compile_definitions(test_feat_publish PRIVATE
    ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_REPO_ROOT="${CMAKE_SOURCE_DIR}/.."
    ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
    ASTRALA_PUB_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_publish/fixtures"
    ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp09/${_pub_build_name}")
endif()
