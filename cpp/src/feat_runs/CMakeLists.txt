# astrala_feat_runs (WP-17): background runs, batches, schedules, the command-line runner's server side; analytics
# insights, alerts and reports. Two features from one library: runs (115), insights (118).
file(GLOB _runs_sources CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
astrala_library(feat_runs SOURCES ${_runs_sources} DEPS app textlib)
target_include_directories(astrala_feat_runs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(astrala_feat_runs PROPERTIES ASTRALA_FEATURE_SET ON)
# Runs execute through the core AgentLoop contract (svc.agent()); the conversation store (WP-07) is used when it is in
# the build (history of a run that continues a chat).
if(TARGET astrala_feat_chats)
  target_link_libraries(astrala_feat_runs PUBLIC astrala_feat_chats)
  target_compile_definitions(astrala_feat_runs PRIVATE ASTRALA_RUNS_WITH_CHATS=1)
endif()

# The sign-in package books a key-started run's tokens on its key (users.count_api_key_use). The provider package's
# scheduler view (header-only, found at run time) needs no link.
if(TARGET astrala_feat_auth)
  target_link_libraries(astrala_feat_runs PUBLIC astrala_feat_auth)
  target_compile_definitions(astrala_feat_runs PRIVATE ASTRALA_RUNS_WITH_AUTH=1)
endif()

file(GLOB _runs_tests CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/feat_runs/*.cpp)
astrala_test(feat_runs SOURCES ${_runs_tests} ${CMAKE_SOURCE_DIR}/tests/app/support.cpp)
target_include_directories(test_feat_runs PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/tests
                                                  ${CMAKE_SOURCE_DIR}/tests/app ${CMAKE_SOURCE_DIR}/src/app)
get_filename_component(_runs_build_name ${CMAKE_BINARY_DIR} NAME)
target_compile_definitions(test_feat_runs PRIVATE
  ASTRALA_APP_ROOT="${CMAKE_SOURCE_DIR}/.."
  ASTRALA_APP_FIXTURES="${CMAKE_SOURCE_DIR}/tests/app/fixtures"
  ASTRALA_APP_SCRATCH="${CMAKE_SOURCE_DIR}/../.test-data/cpp-wp17/${_runs_build_name}"
  ASTRALA_RUNS_FIXTURES="${CMAKE_SOURCE_DIR}/tests/feat_runs/fixtures")
